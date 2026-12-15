#include "mayacompat/mel/Runtime.h"

#include <algorithm>
#include <format>

namespace lila::mayacompat::mel
{
namespace evalimpl
{
[[noreturn]] void undeclared(const std::string& name)
{
    throw CommandError(std::format("\"${}\" is an undeclared variable.", name));
}

/** The storage an indexing expression works on: the variable itself, so nothing is copied, or a temporary. */
const Value& container(const Expr& base, Frame& f, Value& temporary)
{
    if (const auto* v = dynamic_cast<const Var*>(&base))
        return v->declared(f);
    temporary = base.eval(f);
    return temporary;
}

void matrixSize(const Mat& m, int row, int column)
{
    if (row < 0 || row >= m.rows || column < 0 || column >= m.cols)
        throw CommandError(std::format("Matrix element [{}][{}] is out of range.", row, column));
}

/** Runs a loop's body. False ends the loop, with `out` the flow to leave it by. */
bool iterate(const Stmt& body, Frame& f, Flow& out)
{
    const Flow flow = body.exec(f);
    out = flow == Flow::Return ? flow : Flow::Normal;
    return flow != Flow::Break && flow != Flow::Return;
}
} // namespace evalimpl

using namespace evalimpl;

Value* Var::cell(Frame& f) const
{
    return slot >= 0 ? &f.slots[size_t(slot)] : global;
}

Value& Var::declared(Frame& f) const
{
    Value* c = cell(f);
    if (!c || c->none())
        undeclared(name);
    return *c;
}

void Var::assign(Frame& f, const Value& v) const
{
    Value* c = cell(f);
    if (!c)
        undeclared(name);
    store(*c, v);
}

int Index::subscript(Frame& f) const
{
    const int row = toInt(index->eval(f));
    if (!column)
        return row;
    const int col = toInt(column->eval(f));
    Value temporary;
    const Value& m = container(*base, f, temporary);
    if (m.type() != Type::Matrix)
        throw CommandError(std::format("Cannot index a value of type {} twice.", typeName(m.type())));
    const Mat& mat = *m.as<Matrix>();
    matrixSize(mat, row, col);
    return row * mat.cols + col;
}

Value Index::read(Frame& f, int at) const
{
    Value temporary;
    const Value& a = container(*base, f, temporary);
    switch (a.type())
    {
    case Type::Matrix:
        if (column)
            return a.as<Matrix>()->m[size_t(at)];
        break;
    case Type::Vector:
        if (!column && at >= 0 && at < 3)
            return a.as<Vec>()[at];
        break;
    default: break;
    }
    if (column || !isArray(a.type()))
        throw CommandError(std::format("Cannot index a value of type {}.", typeName(a.type())));
    return element(a, at);
}

void Index::write(Frame& f, int at, const Value& v) const
{
    const auto* var = dynamic_cast<const Var*>(base.get());
    Value* cell = var ? var->cell(f) : nullptr;
    if (!cell)
    {
        if (var)
            undeclared(var->name);
        throw CommandError("Only a variable's elements can be assigned.");
    }
    if (column)
    {
        cell->as<Matrix>()->m[size_t(at)] = toFloat(v);
        return;
    }
    if (cell->none())
        *cell = defaultValue(isArray(v.type()) ? v.type() : arrayOf(v.type()));
    setElement(*cell, at, v);
}

Value Component::eval(Frame& f) const
{
    Value temporary;
    const Value& v = container(*base, f, temporary);
    if (v.type() != Type::Vector)
        throw CommandError(std::format("A value of type {} has no x, y or z.", typeName(v.type())));
    return v.as<Vec>()[axis];
}

void Component::assign(Frame& f, const Value& value) const
{
    const auto* place = dynamic_cast<const Place*>(base.get());
    if (!place)
        throw CommandError("Only a variable's components can be assigned.");
    place->update(f, [&](const Value& before) -> Value {
        Vec v = toVec(before);
        v[axis] = toFloat(value);
        return v;
    });
}

Value Binary::eval(Frame& f) const
{
    const Value left = a->eval(f);
    return binary(op, left, b->eval(f));
}

Value Logical::eval(Frame& f) const
{
    const bool first = truth(a->eval(f));
    if (first != both)
        return Value(first);
    return Value(truth(b->eval(f)));
}

Value Assign::eval(Frame& f) const
{
    const auto& place = static_cast<const Place&>(*target);
    if (!compound)
    {
        const Value v = value->eval(f);
        const int at = place.subscript(f);
        place.write(f, at, v);
        return place.read(f, at);
    }
    const Value by = value->eval(f);
    return place.update(f, [&](const Value& before) { return binary(op, before, by); }).second;
}

Value Step::eval(Frame& f) const
{
    const auto& place = static_cast<const Place&>(*target);
    auto [before, after] = place.update(f, [&](const Value& v) { return binary(Op::Add, v, Value(by)); });
    return prefix ? after : before;
}

Value ArrayLiteral::eval(Frame& f) const
{
    std::vector<Value> values;
    values.reserve(items.size());
    Type type = Type::None;
    for (const ExprPtr& item : items)
    {
        values.push_back(item->eval(f));
        const Type t = values.back().type();
        const Type e = isArray(t) ? elementOf(t) : t;
        // The widest of the elements' types.
        if (type == Type::None || (e == Type::String) || (type == Type::Int && e != Type::None) || (type == Type::Float && e == Type::Vector))
            type = e;
    }
    Value out = defaultValue(type == Type::None ? Type::StringArray : arrayOf(type));
    for (size_t i = 0; i < values.size(); ++i)
        setElement(out, int(i), values[i]);
    return out;
}

Value VectorLiteral::eval(Frame& f) const
{
    if (rows.size() == 1 && rows[0].size() == 3)
    {
        Vec v;
        for (int i = 0; i < 3; ++i)
            v[i] = toFloat(rows[0][size_t(i)]->eval(f));
        return v;
    }
    auto m = std::make_shared<Mat>(Mat{int(rows.size()), int(rows[0].size()), {}});
    for (const auto& row : rows)
        for (const ExprPtr& e : row)
            m->m.push_back(toFloat(e->eval(f)));
    return m;
}

Value Catch::eval(Frame& f) const
{
    Runtime& rt = runtime();
    const int depth = rt.depth;
    const bool inMel = rt.inMel;
    const size_t files = rt.files.size();
    std::string message;
    try
    {
        of->eval(f);
        return Value(0);
    }
    catch (const CommandCancelled&)
    {
        throw;
    }
    catch (const Error& e)
    {
        message = e.what();
    }
    catch (const std::exception& e)
    {
        message = e.what();
        if (rt.errorAt && !rt.errorAt->first.empty())
            message = std::format("{} line {}: {}", rt.errorAt->first, rt.errorAt->second, message);
    }
    rt.errorAt.reset();
    rt.depth = depth;
    rt.inMel = inMel;
    rt.files.resize(files);
    if (!quiet)
        write(Output::Error, message);
    return Value(1);
}

Flow Block::exec(Frame& f) const
{
    for (int i = first; i < last; ++i)
        f.slots[size_t(i)] = Value();
    Trace trace(f);
    for (const StmtPtr& s : items)
    {
        trace.line = s->line;
        if (const Flow flow = s->exec(f); flow != Flow::Normal)
            return flow;
    }
    return Flow::Normal;
}

Flow Declare::exec(Frame& f) const
{
    for (const Item& item : items)
    {
        Value& cell = *item.var->cell(f);
        const bool fresh = cell.none();
        if (!fresh && cell.type() != item.type)
            throw CommandError(std::format("Invalid redeclaration of variable \"${}\" as a different type.", item.var->name));
        if (fresh)
        {
            cell = defaultValue(item.type);
            const int size = item.size ? toInt(item.size->eval(f)) : 0;
            if (size < 0)
                throw CommandError(std::format("Invalid size for \"${}\".", item.var->name));
            if (item.type == Type::Matrix)
            {
                Mat& m = *cell.as<Matrix>();
                m.rows = size;
                m.cols = item.columns ? std::max(toInt(item.columns->eval(f)), 0) : 0;
                m.m.assign(size_t(m.rows) * size_t(m.cols), 0.0);
            }
            else if (size > 0)
                setElement(cell, size - 1, defaultValue(elementOf(item.type)));
        }
        if (item.init && (fresh || !onlyNew))
            store(cell, item.init->eval(f));
    }
    return Flow::Normal;
}

Flow If::exec(Frame& f) const
{
    if (truth(condition->eval(f)))
        return yes->exec(f);
    return no ? no->exec(f) : Flow::Normal;
}

Flow While::exec(Frame& f) const
{
    Flow out = Flow::Normal;
    if (bodyFirst && !iterate(*body, f, out))
        return out;
    while (truth(condition->eval(f)))
        if (!iterate(*body, f, out))
            return out;
    return Flow::Normal;
}

Flow For::exec(Frame& f) const
{
    if (declare)
    {
        for (const Declare::Item& item : declare->items)
            if (item.var->slot >= 0)
                f.slots[size_t(item.var->slot)] = Value();
        declare->exec(f);
    }
    for (const ExprPtr& e : init)
        e->eval(f);
    Flow out = Flow::Normal;
    while (!condition || truth(condition->eval(f)))
    {
        if (!iterate(*body, f, out))
            return out;
        for (const ExprPtr& e : step)
            e->eval(f);
    }
    return Flow::Normal;
}

Flow ForIn::exec(Frame& f) const
{
    // A copy, so the body may change the array.
    Value items;
    store(items, list->eval(f));
    if (declare)
        declare->exec(f);
    Flow out = Flow::Normal;
    const size_t n = isArray(items.type()) ? arraySize(items) : 1;
    for (size_t i = 0; i < n; ++i)
    {
        var->assign(f, isArray(items.type()) ? element(items, int(i)) : items);
        if (!iterate(*body, f, out))
            return out;
    }
    return Flow::Normal;
}

Flow Switch::exec(Frame& f) const
{
    for (int i = body->first; i < body->last; ++i)
        f.slots[size_t(i)] = Value();
    const Value v = value->eval(f);
    size_t start = body->items.size();
    for (const auto& [label, at] : cases)
        if (!label)
            start = at;
        else if (truth(binary(Op::Eq, v, label->eval(f))))
        {
            start = at;
            break;
        }
    Trace trace(f);
    for (size_t i = start; i < body->items.size(); ++i)
    {
        trace.line = body->items[i]->line;
        const Flow flow = body->items[i]->exec(f);
        if (flow == Flow::Break)
            return Flow::Normal;
        if (flow != Flow::Normal)
            return flow;
    }
    return Flow::Normal;
}

Flow Return::exec(Frame& f) const
{
    f.result = value ? value->eval(f) : Value();
    return Flow::Return;
}

Flow ProcStmt::exec(Frame& f) const
{
    Runtime& rt = runtime();
    if (def.global)
        rt.procs[def.name] = std::make_shared<Proc>(Proc{f.script->shared_from_this(), &def});
    else
        f.script->locals[def.name] = &def;
    ++rt.generation;
    return Flow::Normal;
}
} // namespace lila::mayacompat::mel
