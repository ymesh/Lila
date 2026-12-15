#include "mayacompat/mel/Ast.h"
#include "mayacompat/mel/Mel.h"
#include "mayacompat/mel/Runtime.h"

#include <array>

/** A parsed script as JSON, for the translator: every node is {"kind", "line", ...}. */
namespace lila::mayacompat::mel
{
namespace
{
namespace dumping
{
const char* typeWord(Type t)
{
    static constexpr std::array<const char*, 10> names = {"", "int", "float", "string", "vector", "matrix", "int[]", "float[]", "string[]", "vector[]"};
    return names[size_t(t)];
}

const char* opWord(Op op)
{
    static constexpr std::array<const char*, 12> names = {"+", "-", "*", "/", "%", "^", "==", "!=", "<", ">", "<=", ">="};
    return names[size_t(op)];
}

json expr(const Expr* e);

template <class T> json list(const std::vector<T>& items)
{
    json out = json::array();
    for (const T& i : items)
        out.push_back(expr(i.get()));
    return out;
}

json constant(const Value& v)
{
    return {{"kind", "literal"}, {"type", typeWord(v.type())}, {"value", toJson(v)}};
}

json shape(const Expr* e)
{
    if (const auto* x = dynamic_cast<const Literal*>(e))
        return constant(x->value);
    if (const auto* x = dynamic_cast<const Var*>(e))
        return {{"kind", "var"}, {"name", x->name}, {"global", x->global != nullptr}, {"loose", x->loose}};
    if (const auto* x = dynamic_cast<const Index*>(e))
        return {{"kind", "index"}, {"of", expr(x->base.get())}, {"at", expr(x->index.get())}, {"column", expr(x->column.get())}};
    if (const auto* x = dynamic_cast<const Component*>(e))
        return {{"kind", "axis"}, {"of", expr(x->base.get())}, {"axis", x->axis}};
    if (const auto* x = dynamic_cast<const Negate*>(e))
        return {{"kind", "negate"}, {"of", expr(x->of.get())}};
    if (const auto* x = dynamic_cast<const Not*>(e))
        return {{"kind", "not"}, {"of", expr(x->of.get())}};
    if (const auto* x = dynamic_cast<const Binary*>(e))
        return {{"kind", "binary"}, {"op", opWord(x->op)}, {"a", expr(x->a.get())}, {"b", expr(x->b.get())}};
    if (const auto* x = dynamic_cast<const Logical*>(e))
        return {{"kind", "logical"}, {"op", x->both ? "&&" : "||"}, {"a", expr(x->a.get())}, {"b", expr(x->b.get())}};
    if (const auto* x = dynamic_cast<const Ternary*>(e))
        return {{"kind", "ternary"}, {"test", expr(x->condition.get())}, {"yes", expr(x->yes.get())}, {"no", expr(x->no.get())}};
    if (const auto* x = dynamic_cast<const Assign*>(e))
        return {{"kind", "assign"}, {"to", expr(x->target.get())}, {"value", expr(x->value.get())}, {"op", x->compound ? opWord(x->op) : ""}};
    if (const auto* x = dynamic_cast<const Step*>(e))
        return {{"kind", "step"}, {"of", expr(x->target.get())}, {"by", x->by}, {"prefix", x->prefix}};
    if (const auto* x = dynamic_cast<const Cast*>(e))
        return {{"kind", "cast"}, {"to", typeWord(x->to)}, {"of", expr(x->of.get())}};
    if (const auto* x = dynamic_cast<const ArrayLiteral*>(e))
        return {{"kind", "array"}, {"items", list(x->items)}};
    if (const auto* x = dynamic_cast<const VectorLiteral*>(e))
    {
        json rows = json::array();
        for (const auto& row : x->rows)
            rows.push_back(list(row));
        return {{"kind", "vector"}, {"rows", rows}};
    }
    if (const auto* x = dynamic_cast<const Catch*>(e))
        return {{"kind", "catch"}, {"of", expr(x->of.get())}, {"quiet", x->quiet}};
    if (const auto* x = dynamic_cast<const CallExpr*>(e))
    {
        json args = json::array();
        for (const Argument& a : x->args)
            args.push_back({{"as", a.kind == Argument::Flag ? "flag" : a.kind == Argument::Word ? "word" : "value"}, {"text", a.text}, {"value", expr(a.value.get())}});
        return {{"kind", "call"}, {"name", x->name}, {"args", args}};
    }
    return {{"kind", "unknown"}};
}

json expr(const Expr* e)
{
    if (!e)
        return nullptr;
    json out = shape(e);
    out["line"] = e->line;
    return out;
}

json stmt(const Stmt* s);

json block(const Block* b)
{
    json out = json::array();
    if (b)
        for (const StmtPtr& s : b->items)
            out.push_back(stmt(s.get()));
    return out;
}

json body(const Stmt* s)
{
    if (!s)
        return nullptr;
    const auto* b = dynamic_cast<const Block*>(s);
    return b ? block(b) : json::array({stmt(s)});
}

json declared(const Declare* d)
{
    if (!d)
        return nullptr;
    json items = json::array();
    for (const Declare::Item& i : d->items)
        items.push_back({{"name", i.var->name}, {"global", i.var->global != nullptr}, {"type", typeWord(i.type)}, {"size", expr(i.size.get())},
                         {"columns", expr(i.columns.get())}, {"value", expr(i.init.get())}});
    return {{"kind", "declare"}, {"items", items}, {"onlyNew", d->onlyNew}, {"line", d->line}};
}

json proc(const ProcDef& p)
{
    json params = json::array();
    for (const ProcDef::Param& a : p.params)
        params.push_back({{"name", a.name}, {"type", typeWord(a.type)}});
    return {{"kind", "proc"}, {"name", p.name}, {"global", p.global}, {"returns", typeWord(p.returns)}, {"params", params}, {"body", block(p.body.get())}};
}

json shape(const Stmt* s)
{
    if (const auto* x = dynamic_cast<const Block*>(s))
        return {{"kind", "block"}, {"body", block(x)}};
    if (const auto* x = dynamic_cast<const ExprStmt*>(s))
        return {{"kind", "expr"}, {"value", expr(x->expr.get())}};
    if (const auto* x = dynamic_cast<const Declare*>(s))
        return declared(x);
    if (const auto* x = dynamic_cast<const If*>(s))
        return {{"kind", "if"}, {"test", expr(x->condition.get())}, {"yes", body(x->yes.get())}, {"no", body(x->no.get())}};
    if (const auto* x = dynamic_cast<const While*>(s))
        return {{"kind", "while"}, {"test", expr(x->condition.get())}, {"body", body(x->body.get())}, {"bodyFirst", x->bodyFirst}};
    if (const auto* x = dynamic_cast<const For*>(s))
        return {{"kind", "for"}, {"declare", declared(x->declare.get())}, {"init", list(x->init)}, {"test", expr(x->condition.get())},
                {"step", list(x->step)}, {"body", body(x->body.get())}};
    if (const auto* x = dynamic_cast<const ForIn*>(s))
        return {{"kind", "forIn"}, {"declare", declared(x->declare.get())}, {"var", expr(x->var.get())}, {"list", expr(x->list.get())}, {"body", body(x->body.get())}};
    if (const auto* x = dynamic_cast<const Switch*>(s))
    {
        json cases = json::array();
        for (const auto& [value, first] : x->cases)
            cases.push_back({{"value", expr(value.get())}, {"first", first}});
        return {{"kind", "switch"}, {"value", expr(x->value.get())}, {"cases", cases}, {"body", block(x->body.get())}};
    }
    if (const auto* x = dynamic_cast<const Jump*>(s))
        return {{"kind", x->flow == Flow::Break ? "break" : "continue"}};
    if (const auto* x = dynamic_cast<const Return*>(s))
        return {{"kind", "return"}, {"value", expr(x->value.get())}};
    if (const auto* x = dynamic_cast<const ProcStmt*>(s))
        return proc(x->def);
    return {{"kind", "unknown"}};
}

json stmt(const Stmt* s)
{
    if (!s)
        return nullptr;
    json out = shape(s);
    out["line"] = s->line;
    return out;
}
} // namespace dumping
} // namespace

json dump(const std::string& source, const std::string& filename)
{
    const std::shared_ptr<Script> script = parse(source, filename);
    json out = json::array();
    for (const StmtPtr& s : script->items)
        out.push_back(dumping::stmt(s.get()));
    return out;
}
} // namespace lila::mayacompat::mel
