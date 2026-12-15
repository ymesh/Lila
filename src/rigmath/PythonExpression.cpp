#include "rigmath/PythonExpression.h"

#include "core/Log.h"
#include "core/Profile.h"
#include "ops/Command.h"
#include "scene/Anim.h"
#include "scene/Graph.h"
#include "scene/Node.h"
#include "scene/Relocate.h"
#include "scene/RigUtil.h"
#include "scene/Simulation.h"

#include <cctype>
#include <cstring>
#include <map>
#include <mutex>
#include <set>

namespace lila::scene::pyexpr
{
namespace
{
Evaluator& evaluatorSlot()
{
    static Evaluator fn;
    return fn;
}
std::mutex& evaluatorLock()
{
    static std::mutex m;
    return m;
}

const char* portTypeName(PlugType t)
{
    switch (t)
    {
    case PlugType::Bool: return "bool";
    case PlugType::Int:
    case PlugType::Enum: return "int";
    case PlugType::Float: return "float";
    case PlugType::Vec3: return "vector";
    case PlugType::Matrix: return "matrix";
    case PlugType::String: return "string";
    default: return "";
    }
}

/** The node's ports: added inputs (and v0, v1 ... from the inputs array), then output and the added outputs. */
struct Ports
{
    std::vector<int> inAttrs;
    std::vector<Port> ins;
    std::vector<int> outAttrs;
    std::vector<Port> outs;
    std::string error;
};

Ports portsOf(const Node& n)
{
    Ports p;
    p.outAttrs.push_back(kOutput);
    p.outs.push_back({"output", PlugType::Float});
    const auto& attrs = n.type().attrs;
    for (int i = 0; i < int(attrs.size()); ++i)
    {
        const AttrDef& d = attrs[size_t(i)];
        if (!(d.flags & AttrUser) || (d.flags & AttrHidden))
            continue;
        if (!*portTypeName(d.type) || (d.flags & AttrArray))
        {
            if (p.error.empty())
                p.error = d.name + " is a " + ((d.flags & AttrArray) ? std::string("array") : std::string(typeName(d.type))) +
                          ": ports are a single float, int, bool, vector, matrix or string";
            continue;
        }
        if (d.flags & AttrOutput)
        {
            p.outAttrs.push_back(i);
            p.outs.push_back({d.name, d.type});
        }
        else
        {
            p.inAttrs.push_back(i);
            p.ins.push_back({d.name, d.type});
        }
    }
    return p;
}

// ------------------------------------------------------------------------------------------------ packing into doubles

/** Values and bytes as doubles, for the simulation cache: its state and sampled inputs are double vectors. */
void packBytes(std::vector<double>& out, std::string_view bytes)
{
    out.push_back(double(bytes.size()));
    const size_t at = out.size();
    out.resize(at + (bytes.size() + sizeof(double) - 1) / sizeof(double), 0.0);
    if (!bytes.empty())
        std::memcpy(out.data() + at, bytes.data(), bytes.size());
}

std::string unpackBytes(const std::vector<double>& in, size_t& at)
{
    if (at >= in.size())
        return {};
    const size_t size = size_t(in[at++]);
    const size_t words = (size + sizeof(double) - 1) / sizeof(double);
    if (at + words > in.size())
        throw std::runtime_error("pythonExpression: damaged simulation state");
    std::string s(size, '\0');
    if (size)
        std::memcpy(s.data(), in.data() + at, size);
    at += words;
    return s;
}

void packValue(std::vector<double>& out, const PlugValue& v, PlugType t)
{
    switch (t)
    {
    case PlugType::Bool: out.push_back(std::get<bool>(v) ? 1.0 : 0.0); break;
    case PlugType::Int:
    case PlugType::Enum: out.push_back(double(std::get<int64_t>(v))); break;
    case PlugType::Float: out.push_back(std::get<double>(v)); break;
    case PlugType::Vec3:
    {
        const glm::dvec3& p = std::get<glm::dvec3>(v);
        out.insert(out.end(), {p.x, p.y, p.z});
        break;
    }
    case PlugType::Matrix:
    {
        const glm::dmat4& m = std::get<glm::dmat4>(v);
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r)
                out.push_back(m[c][r]);
        break;
    }
    case PlugType::String: packBytes(out, std::get<std::string>(v)); break;
    default: break;
    }
}

PlugValue unpackValue(const std::vector<double>& in, size_t& at, PlugType t)
{
    auto next = [&] {
        if (at >= in.size())
            throw std::runtime_error("pythonExpression: damaged simulation state");
        return in[at++];
    };
    switch (t)
    {
    case PlugType::Bool: return next() != 0.0;
    case PlugType::Int:
    case PlugType::Enum: return int64_t(next());
    case PlugType::Float: return next();
    case PlugType::Vec3:
    {
        glm::dvec3 p;
        for (int i = 0; i < 3; ++i)
            p[i] = next();
        return p;
    }
    case PlugType::Matrix:
    {
        glm::dmat4 m;
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r)
                m[c][r] = next();
        return m;
    }
    case PlugType::String: return unpackBytes(in, at);
    default: return 0.0;
    }
}

// ------------------------------------------------------------------------------------------------ published frames

/** Each stateful node's outputs for one frame, published by the evaluate hook for compute to read. */
struct Published
{
    int64_t frame = 0;
    uint64_t checkedVersion = 0;
    std::shared_ptr<const sim::Frame> source;
    std::vector<PlugValue> outputs;
    std::string error;
    bool valid = false;
};

struct Store
{
    std::mutex mutex;
    std::set<NodeId> nodes;
    std::map<NodeId, Published> published;
};

Store& store()
{
    // Leaked: the hook can run while statics are destroyed at exit.
    static Store* s = new Store;
    return *s;
}

/** A stateful frame's state vector: the pickled state, then each output. */
std::vector<PlugValue> outputsOfState(const std::vector<double>& state, const std::vector<Port>& outs)
{
    size_t at = 0;
    unpackBytes(state, at);
    std::vector<PlugValue> values;
    for (const Port& p : outs)
        values.push_back(unpackValue(state, at, p.type));
    return values;
}

/** Whether code uses name as a bare identifier: outside strings and comments, not after a dot. */
bool mentions(const std::string& code, std::string_view name)
{
    auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
    char quote = 0;
    for (size_t i = 0; i < code.size(); ++i)
    {
        const char c = code[i];
        if (quote)
        {
            if (c == '\\')
                ++i;
            else if (c == quote)
                quote = 0;
            continue;
        }
        if (c == '"' || c == '\'')
            quote = c;
        else if (c == '#')
            while (i + 1 < code.size() && code[i + 1] != '\n')
                ++i;
        else if (code.compare(i, name.size(), name) == 0 && (i == 0 || (!word(code[i - 1]) && code[i - 1] != '.')) &&
                 (i + name.size() >= code.size() || !word(code[i + name.size()])))
            return true;
    }
    return false;
}

class PythonNode final : public Node
{
public:
    ~PythonNode() override
    {
        std::lock_guard lock(store().mutex);
        store().nodes.erase(id());
        store().published.erase(id());
    }

    void compute(const EvalContext& ctx) override
    {
        LILA_ZONE();
        (void)ctx;
        const Ports p = portsOf(*this);
        if (as<bool>(kStateful))
        {
            std::vector<PlugValue> values;
            std::string error = p.error;
            {
                std::lock_guard lock(store().mutex);
                store().nodes.insert(id());
                if (auto it = store().published.find(id()); it != store().published.end())
                {
                    if (it->second.valid && it->second.outputs.size() == p.outs.size())
                        values = it->second.outputs;
                    if (error.empty())
                        error = it->second.error;
                }
            }
            for (size_t i = 0; i < p.outAttrs.size(); ++i)
                setOutput(p.outAttrs[i], i < values.size() ? values[i] : type().attrs[size_t(p.outAttrs[i])].defaultValue);
            setOutput(kError, error);
            return;
        }
        {
            std::lock_guard lock(store().mutex);
            store().nodes.erase(id());
        }
        Call c;
        c.code = as<std::string>(kCode);
        for (const auto& [index, v] : elements(kInputs))
            if (index >= 0 && index < 4096)
                c.inputs.emplace_back("v" + std::to_string(index), v);
        for (size_t i = 0; i < p.inAttrs.size(); ++i)
            c.inputs.emplace_back(p.ins[i].name, value(p.inAttrs[i]));
        c.outputs = p.outs;
        c.time = as<double>(kTime);
        c.frame = as<double>(kFrame);
        Result r;
        std::string error = p.error;
        if (!c.code.empty() && !run(c, r) && error.empty())
            error = r.error;
        std::vector<std::string> unset;
        for (size_t i = 0; i < p.outAttrs.size(); ++i)
        {
            const bool got = i < r.outputs.size() && r.outputs[i];
            setOutput(p.outAttrs[i], got ? *r.outputs[i] : type().attrs[size_t(p.outAttrs[i])].defaultValue);
            if (!got && i > 0 && r.error.empty() && !c.code.empty())
                unset.push_back(p.outs[i].name);
        }
        if (error.empty() && !unset.empty())
        {
            error = "the code didn't set " + unset[0];
            for (size_t i = 1; i < unset.size(); ++i)
                error += (i + 1 == unset.size() ? " or " : ", ") + unset[i];
        }
        setOutput(kError, error);
    }

    PlaybackExtra playbackExtra(const EvalContext& ctx) const override
    {
        if (!as<bool>(kStateful))
            return {};
        std::lock_guard lock(store().mutex);
        auto it = store().published.find(id());
        // Outputs from another frame's state are a placeholder until the hook publishes this frame's.
        const bool current = it != store().published.end() && it->second.valid && it->second.frame == sim::frameOf(ctx.time);
        return {nullptr, 0, current};
    }

    void beforeSet(Graph& g, const PlugRef& p, const PlugValue& v) override
    {
        // Code that reads time or frame gets the scene's clock, unless something already drives them.
        if (p.attr != kCode || !std::holds_alternative<std::string>(v))
            return;
        const std::string& code = std::get<std::string>(v);
        if (!(mentions(code, "time") || mentions(code, "frame")) || g.source({id(), kTime}) || g.source({id(), kFrame}))
            return;
        Node* clock = g.createNode(*types::find("sceneTime"), name() + "_time");
        g.connect({clock->id(), 0}, {id(), kTime});
        g.connect({clock->id(), 1}, {id(), kFrame});
    }
};

// ------------------------------------------------------------------------------------------------ the simulation

class Solver final : public sim::Solver
{
public:
    explicit Solver(NodeId node) : mNode(node) {}

    sim::Setup configure(Graph& g) override
    {
        const Node* n = g.node(mNode);
        if (!n || !n->as<bool>(kStateful))
            throw std::invalid_argument("not a stateful pythonExpression");
        mPorts = portsOf(*n);
        if (!mPorts.error.empty())
            throw std::invalid_argument(mPorts.error);
        mCode = n->as<std::string>(kCode);
        mStart = n->as<int64_t>(kStartFrame);
        sim::Setup s;
        s.startFrame = mStart;
        s.variableState = true;
        s.loops = false;
        s.reads = {mNode};
        uint64_t h = sim::hashBytes(mCode.data(), mCode.size());
        for (const std::vector<Port>* list : {&mPorts.ins, &mPorts.outs})
            for (const Port& p : *list)
            {
                h = sim::hashBytes(p.name.data(), p.name.size(), h);
                h = sim::hashBytes(&p.type, sizeof p.type, h);
            }
        s.paramsHash = h;
        return s;
    }

    void sample(Graph& g, std::vector<double>& inputs) override
    {
        const Node* n = g.node(mNode);
        const auto& array = n->elements(kInputs);
        inputs.push_back(double(array.size()));
        for (const auto& [index, v] : array)
            inputs.insert(inputs.end(), {double(index), std::get<double>(v)});
        for (size_t i = 0; i < mPorts.inAttrs.size(); ++i)
            packValue(inputs, n->value(mPorts.inAttrs[i]), mPorts.ins[i].type);
    }

    void reset(const std::vector<double>& inputs, std::vector<double>& state) override
    {
        const double fps = sim::framesPerSecond();
        runStep(inputs, state, true, double(mStart) / fps, 1.0 / fps);
    }

    void step(const std::vector<double>& inputs, std::vector<double>& state, const sim::StepInfo& at) override
    {
        runStep(inputs, state, false, at.seconds, at.dt);
    }

    void pose(const std::vector<double>&, const std::vector<double>&, std::vector<glm::dmat4>& world) override { world.clear(); }

private:
    void runStep(const std::vector<double>& inputs, std::vector<double>& state, bool first, double seconds, double dt)
    {
        Call c;
        c.code = mCode;
        c.stateful = true;
        c.first = first;
        c.time = seconds;
        c.frame = seconds * sim::framesPerSecond();
        c.dt = dt;
        size_t at = 0;
        const size_t count = size_t(inputs.at(at++));
        for (size_t i = 0; i < count; ++i, at += 2)
            c.inputs.emplace_back("v" + std::to_string(int64_t(inputs.at(at))), inputs.at(at + 1));
        for (const Port& p : mPorts.ins)
            c.inputs.emplace_back(p.name, unpackValue(inputs, at, p.type));
        c.outputs = mPorts.outs;
        // A frame that doesn't set an output keeps the one before.
        std::vector<PlugValue> held;
        if (!first && !state.empty())
        {
            size_t s = 0;
            c.state = unpackBytes(state, s);
            for (const Port& p : mPorts.outs)
                held.push_back(unpackValue(state, s, p.type));
        }
        Result r;
        if (!mCode.empty() && !run(c, r))
            throw std::runtime_error(r.error);
        std::vector<double> next;
        packBytes(next, r.state);
        for (size_t i = 0; i < mPorts.outs.size(); ++i)
        {
            const PlugValue v = i < r.outputs.size() && r.outputs[i] ? *r.outputs[i]
                                : i < held.size()                    ? held[i]
                                                                     : defaultFor(mPorts.outs[i].type);
            packValue(next, v, mPorts.outs[i].type);
        }
        state = std::move(next);
    }

    NodeId mNode;
    Ports mPorts;
    std::string mCode;
    int64_t mStart = 0;
};

/** After each evaluation: brings every stateful node's published outputs to the current frame. */
void afterEvaluate(Graph& g)
{
    if (sim::sampling())
        return;
    std::vector<NodeId> ids;
    {
        std::lock_guard lock(store().mutex);
        ids.assign(store().nodes.begin(), store().nodes.end());
    }
    if (ids.empty())
        return;
    LILA_ZONE();
    const int64_t frame = sim::frameOf(g.time());
    bool touched = false;
    for (NodeId id : ids)
    {
        Node* n = g.node(id);
        if (!n || n->type().name != kType || !n->as<bool>(kStateful))
        {
            std::lock_guard lock(store().mutex);
            store().nodes.erase(id);
            store().published.erase(id);
            continue;
        }
        {
            std::lock_guard lock(store().mutex);
            const Published& e = store().published[id];
            if (e.checkedVersion == g.version() && e.frame == frame && e.valid)
                continue;
        }
        std::shared_ptr<const sim::Frame> f;
        std::vector<PlugValue> values;
        std::string error;
        try
        {
            f = sim::simulate(g, id, frame);
            values = outputsOfState(f->state, portsOf(*n).outs);
        }
        catch (const std::exception& ex)
        {
            error = ex.what();
        }
        std::lock_guard lock(store().mutex);
        Published& e = store().published[id];
        if (!error.empty())
        {
            if (error != e.error)
            {
                log::warn("{}: {}", n->path(), error);
                e.error = error;
                g.touch(id);
                touched = true;
            }
        }
        else if (f != e.source || e.frame != frame || !e.valid || !e.error.empty())
        {
            e.source = f;
            e.frame = frame;
            e.outputs = std::move(values);
            e.error.clear();
            e.valid = true;
            g.touch(id);
            touched = true;
        }
        e.checkedVersion = g.version();
    }
    if (touched)
        g.evaluate();
}

// ------------------------------------------------------------------------------------------------ the command

/** A port named by a type, or by a plug to connect (which gives the type). */
struct PortSpec
{
    std::string name;
    PlugType type = PlugType::Float;
    std::optional<PlugRef> plug;
};

std::vector<PortSpec> specsOf(Graph& g, const json& j, const char* flag)
{
    if (j.is_null())
        return {};
    if (!j.is_object())
        throw CommandError(std::string("pythonExpression: ") + flag + " takes a dict of name: type or name: 'node.attr'");
    std::vector<PortSpec> out;
    for (const auto& [name, v] : j.items())
    {
        if (!v.is_string())
            throw CommandError(std::string("pythonExpression: ") + flag + "['" + name + "'] must be a type name or a plug");
        const std::string text = v.get<std::string>();
        PortSpec s;
        s.name = name;
        if (text.find('.') != std::string::npos)
        {
            try
            {
                s.plug = g.plug(text);
            }
            catch (const std::invalid_argument& e)
            {
                throw CommandError(std::string("pythonExpression: ") + e.what());
            }
            const AttrDef& d = g.attr(*s.plug);
            s.type = s.plug->component >= 0 ? PlugType::Float : d.type == PlugType::Enum ? PlugType::Int : d.type;
            if (!*portTypeName(s.type) || ((d.flags & AttrArray) && s.plug->element < 0))
                throw CommandError("pythonExpression: " + text + " is a " + typeName(d.type) +
                                   "; ports are a single float, int, bool, vector, matrix or string");
        }
        else
            try
            {
                s.type = portType(text);
            }
            catch (const std::invalid_argument& e)
            {
                throw CommandError(std::string("pythonExpression: ") + e.what());
            }
        out.push_back(std::move(s));
    }
    return out;
}

void addPorts(Graph& g, Node& n, const std::vector<PortSpec>& specs, bool output)
{
    for (const PortSpec& s : specs)
    {
        int index = n.type().attrIndex(s.name);
        if (index >= 0)
        {
            const AttrDef& d = n.type().attrs[size_t(index)];
            if (!(d.flags & AttrUser) || bool(d.flags & AttrOutput) != output || d.type != s.type)
                throw CommandError("pythonExpression: " + n.name() + " already has " + s.name + ", as " +
                                   ((d.flags & AttrUser) ? std::string(portTypeName(d.type)) + ((d.flags & AttrOutput) ? " output" : " input")
                                                         : std::string("one of its own attributes")));
        }
        else
        {
            AttrDef def{.name = s.name, .type = s.type, .defaultValue = defaultFor(s.type), .flags = output ? uint32_t(AttrOutput) : uint32_t(0)};
            if (!output && (s.type == PlugType::Float || s.type == PlugType::Int || s.type == PlugType::Bool))
                def.flags |= AttrKeyable;
            try
            {
                index = g.addAttr(n.id(), def);
            }
            catch (const std::invalid_argument& e)
            {
                throw CommandError(std::string("pythonExpression: ") + e.what());
            }
        }
        if (s.plug)
        {
            if (output)
                g.connect({n.id(), index}, *s.plug, true);
            else
                g.connect(*s.plug, {n.id(), index}, true);
        }
    }
}

json describe(Graph& g, const Node& n)
{
    json ins = json::object(), outs = json::object();
    for (const AttrDef& d : n.type().attrs)
        if ((d.flags & AttrUser) && !(d.flags & AttrHidden))
            ((d.flags & AttrOutput) ? outs : ins)[d.name] = portTypeName(d.type);
    (void)g;
    return {{"node", n.path()},
            {"code", n.as<std::string>(kCode)},
            {"inputs", ins},
            {"outputs", outs},
            {"stateful", n.as<bool>(kStateful)},
            {"startFrame", n.as<int64_t>(kStartFrame)},
            {"error", n.as<std::string>(kError)}};
}
} // namespace

void setEvaluator(Evaluator fn)
{
    std::lock_guard lock(evaluatorLock());
    evaluatorSlot() = std::move(fn);
}

bool run(const Call& call, Result& result)
{
    Evaluator fn;
    {
        std::lock_guard lock(evaluatorLock());
        fn = evaluatorSlot();
    }
    result = {};
    if (!fn)
    {
        result.error = "Python isn't running";
        return false;
    }
    fn(call, result);
    return result.error.empty();
}

PlugType portType(const std::string& name)
{
    static const std::map<std::string, PlugType, std::less<>> kinds = {
        {"float", PlugType::Float}, {"double", PlugType::Float}, {"int", PlugType::Int},       {"bool", PlugType::Bool},
        {"vector", PlugType::Vec3}, {"vec3", PlugType::Vec3},     {"matrix", PlugType::Matrix}, {"string", PlugType::String}};
    auto it = kinds.find(name);
    if (it == kinds.end())
        throw std::invalid_argument("unknown port type '" + name + "': use float, int, bool, vector, matrix or string");
    return it->second;
}

void registerTypes()
{
    if (types::find(kType))
        return;
    NodeType t;
    t.name = kType;
    t.icon = "brand-python";
    t.userOutputs = true;
    t.evaluatingThread = true;
    t.doc = "Python computing outputs from inputs. Add ports with addAttr (output=True for outputs) or the pythonExpression command. "
            "Turn on stateful to keep values from frame to frame. Slower than rig math nodes and Lila only.";
    t.ownAttrs = {
        {.name = "code", .type = PlugType::String, .defaultValue = std::string(), .flags = AttrInput | AttrStorable | AttrCode,
         .doc = "Python. Each input is a variable of its name, and assigning to an output's name sets it. A single expression sets output. "
                "time, frame, math's functions and lila.math's Vector, Matrix, Quat and Rotator are in scope; v0, v1 ... are the inputs array. "
                "Stateful: state is a dict kept from frame to frame, first is true on the start frame, dt is the seconds per frame."},
        {.name = "inputs", .type = PlugType::Float, .defaultValue = 0.0, .flags = AttrInput | AttrStorable | AttrArray, .doc = "Numbers the code reads as v0, v1 ..."},
        {.name = "output", .type = PlugType::Float, .defaultValue = 0.0, .flags = AttrOutput, .doc = "What a single expression returns, or what the code assigns to output."},
        {.name = "error", .type = PlugType::String, .defaultValue = std::string(), .flags = AttrOutput, .doc = "Why the last run failed."},
        {.name = "time", .type = PlugType::Float, .defaultValue = 0.0, .flags = AttrInput, .doc = "Seconds, as time in the code."},
        {.name = "frame", .type = PlugType::Float, .defaultValue = 0.0, .flags = AttrInput, .doc = "The frame, as frame in the code."},
        {.name = "stateful", .type = PlugType::Bool, .defaultValue = false, .flags = AttrInput | AttrStorable,
         .doc = "Keep state from frame to frame. Simulated from the start frame and cached, so scrubbing matches playback."},
        {.name = "startFrame", .type = PlugType::Int, .defaultValue = int64_t(0), .flags = AttrInput | AttrStorable,
         .doc = "Stateful: the frame where state starts empty and first is true."},
    };
    t.create = [] { return std::make_unique<PythonNode>(); };
    types::registerType(std::move(t));
    relocate::registerNeutral(kType);

    sim::registerSolverType({.nodeType = "pythonExpressionState",
                             .create = [](Graph&, NodeId node) -> std::unique_ptr<sim::Solver> { return std::make_unique<Solver>(node); },
                             .matches = [](const Node& n) { return n.type().name == kType && n.as<bool>(kStateful); }});
    Graph::addEvaluateHook([](Graph& g, bool after) {
        if (after)
            afterEvaluate(g);
    });
}

void registerCommands()
{
    using T = ArgType;
    ops::registerCommand({
        .name = "pythonExpression",
        .doc = "Make a pythonExpression node, or edit the one given: Python computing outputs from typed inputs. "
               "pythonExpression(code='aim = Matrix(...)', inputs={'target': 'ctrl.worldMatrix', 'gain': 'float'}, outputs={'aim': 'box.offsetParentMatrix'}). "
               "A port is a type (float, int, bool, vector, matrix, string) or a plug to connect, which gives the type. "
               "stateful=True keeps state from frame to frame. Returns the node, or with query its code, ports and settings.",
        .positionalDoc = "node",
        .flags = {{"name", "n", T::String, nullptr, "Name for a new node."},
                  {"code", "c", T::String, nullptr, "The Python."},
                  {"inputs", "i", T::Any, nullptr, "Inputs to add: {name: type or 'node.attr'}. Plugs are connected into them."},
                  {"outputs", "o", T::Any, nullptr, "Outputs to add: {name: type or 'node.attr'}. They are connected to the plugs."},
                  {"remove", "rm", T::List, nullptr, "Ports to delete, by name."},
                  {"stateful", "st", T::Bool, nullptr, "Keep state from frame to frame (state, first and dt in the code)."},
                  {"startFrame", "sf", T::Int, nullptr, "Stateful: the frame state starts empty. Defaults to the playback start."},
                  {"query", "q", T::Bool, false, "Return {node, code, inputs, outputs, stateful, startFrame, error}."}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            if (a.positional.size() > 1)
                throw CommandError("pythonExpression: give one node");
            Node* n = nullptr;
            if (!a.positional.empty())
            {
                n = &rigutil::nodeNamed(a.positional[0].get<std::string>(), "pythonExpression");
                if (n->type().name != kType)
                    throw CommandError("pythonExpression: " + n->name() + " is a " + n->type().name + ", not a pythonExpression");
            }
            if (a.get<bool>("query"))
            {
                if (!n)
                    throw CommandError("pythonExpression: query needs a node");
                return describe(g, *n);
            }
            const std::vector<PortSpec> ins = specsOf(g, a.get<json>("inputs", json()), "inputs");
            const std::vector<PortSpec> outs = specsOf(g, a.get<json>("outputs", json()), "outputs");
            if (!n)
            {
                n = g.createNode(*types::find(kType), a.get<std::string>("name", "pythonExpression"));
                if (!a.has("startFrame"))
                    g.setValue({n->id(), kStartFrame}, int64_t(sim::frameOf(anim::playback().minTime)));
            }
            if (a.has("remove"))
                for (const json& r : a.get<json>("remove"))
                {
                    const std::string name = r.is_string() ? r.get<std::string>() : r.dump();
                    const int i = n->type().attrIndex(name);
                    if (i < 0 || !(n->type().attrs[size_t(i)].flags & AttrUser))
                        throw CommandError("pythonExpression: " + n->name() + " has no port " + name);
                    g.deleteAttr({n->id(), i});
                }
            addPorts(g, *n, ins, false);
            addPorts(g, *n, outs, true);
            if (a.has("startFrame"))
                g.setValue({n->id(), kStartFrame}, int64_t(a.get<int>("startFrame")));
            if (a.has("stateful"))
                g.setValue({n->id(), kStateful}, a.get<bool>("stateful"));
            if (a.has("code"))
                g.setValue({n->id(), kCode}, a.get<std::string>("code"));
            return n->path();
        },
    });
}
} // namespace lila::scene::pyexpr
