#pragma once

#include "mayacompat/mel/Value.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace lila::mayacompat::mel
{
struct Script;

/** One activation of a proc or of a script's top level. */
struct Frame
{
    Script* script = nullptr;
    std::vector<Value> slots;
    Value result;
};

enum class Flow : uint8_t
{
    Normal,
    Break,
    Continue,
    Return,
};

struct Expr
{
    int line = 0;
    virtual ~Expr() = default;
    virtual Value eval(Frame& f) const = 0;
};
using ExprPtr = std::unique_ptr<Expr>;

struct Literal : Expr
{
    Value value;
    Value eval(Frame&) const override { return value; }
};

struct Place : Expr
{
    virtual void assign(Frame& f, const Value& v) const = 0;
    /** Replaces the value with change(value), evaluating subscripts once. Returns {before, after}. */
    template <class F> std::pair<Value, Value> update(Frame& f, F change) const
    {
        const int at = subscript(f);
        Value before = read(f, at);
        Value after = change(before);
        write(f, at, after);
        return {std::move(before), read(f, at)};
    }
    virtual int subscript(Frame&) const { return 0; }
    virtual Value read(Frame& f, int at) const = 0;
    virtual void write(Frame& f, int at, const Value& v) const = 0;
};

/** A global variable's cell, a local's slot, or neither when the name is not declared. */
struct Var final : Place
{
    std::string name;
    Value* global = nullptr;
    int slot = -1;
    /** At a block's top level: the name may be a global declared by another script, but assigning makes a local. */
    bool loose = false;

    Value* cell(Frame& f) const;
    /** The cell, which must hold a value. */
    Value& declared(Frame& f) const;
    Value eval(Frame& f) const override { return declared(f); }
    void assign(Frame& f, const Value& v) const override;
    Value read(Frame& f, int) const override { return declared(f); }
    void write(Frame& f, int, const Value& v) const override { assign(f, v); }
};

struct Index final : Place
{
    ExprPtr base;
    ExprPtr index;
    ExprPtr column; // of a matrix element
    Value eval(Frame& f) const override { return read(f, subscript(f)); }
    void assign(Frame& f, const Value& v) const override { write(f, subscript(f), v); }
    int subscript(Frame& f) const override;
    Value read(Frame& f, int at) const override;
    void write(Frame& f, int at, const Value& v) const override;
};

struct Component final : Place
{
    ExprPtr base;
    int axis = 0;
    Value eval(Frame& f) const override;
    void assign(Frame& f, const Value& v) const override;
    Value read(Frame& f, int) const override { return eval(f); }
    void write(Frame& f, int, const Value& v) const override { assign(f, v); }
};

struct Negate final : Expr
{
    ExprPtr of;
    Value eval(Frame& f) const override { return negate(of->eval(f)); }
};

struct Not final : Expr
{
    ExprPtr of;
    Value eval(Frame& f) const override { return Value(!truth(of->eval(f))); }
};

struct Binary final : Expr
{
    Op op = Op::Add;
    ExprPtr a, b;
    Value eval(Frame& f) const override;
};

struct Logical final : Expr
{
    bool both = false; // && rather than ||
    ExprPtr a, b;
    Value eval(Frame& f) const override;
};

struct Ternary final : Expr
{
    ExprPtr condition, yes, no;
    Value eval(Frame& f) const override { return truth(condition->eval(f)) ? yes->eval(f) : no->eval(f); }
};

struct Assign final : Expr
{
    ExprPtr target; // a Place
    ExprPtr value;
    bool compound = false;
    Op op = Op::Add;
    Value eval(Frame& f) const override;
};

struct Step final : Expr
{
    ExprPtr target; // a Place
    int by = 1;
    bool prefix = false;
    Value eval(Frame& f) const override;
};

struct Cast final : Expr
{
    Type to = Type::Int;
    ExprPtr of;
    Value eval(Frame& f) const override { return convert(of->eval(f), to); }
};

struct ArrayLiteral final : Expr
{
    std::vector<ExprPtr> items;
    Value eval(Frame& f) const override;
};

/** <<x, y, z>>, or a matrix when there are rows or the row is not three long. */
struct VectorLiteral final : Expr
{
    std::vector<std::vector<ExprPtr>> rows;
    Value eval(Frame& f) const override;
};

struct Catch final : Expr
{
    ExprPtr of;
    bool quiet = false;
    Value eval(Frame& f) const override;
};

struct Argument
{
    enum Kind : uint8_t
    {
        Plain,
        Flag, // an unquoted -word
        Word, // an unquoted word
    };
    Kind kind = Plain;
    std::string text;
    ExprPtr value;
};

struct Proc;
struct Args;
using BuiltinFn = Value (*)(Args&);

struct CallExpr final : Expr
{
    std::string name;
    std::vector<Argument> args;

    /** What the name resolved to, for the runtime generation it was resolved in. */
    struct Target
    {
        uint64_t generation = 0;
        std::shared_ptr<Proc> proc;
        BuiltinFn builtin = nullptr;
        const void* command = nullptr;
    };
    mutable Target target;

    Value eval(Frame& f) const override;
};

struct Stmt
{
    int line = 0;
    virtual ~Stmt() = default;
    virtual Flow exec(Frame& f) const = 0;
};
using StmtPtr = std::unique_ptr<Stmt>;

struct Block final : Stmt
{
    std::vector<StmtPtr> items;
    /** Slots of the variables declared inside, cleared on entry. */
    int first = 0, last = 0;
    Flow exec(Frame& f) const override;
};

struct ExprStmt final : Stmt
{
    ExprPtr expr;
    Flow exec(Frame& f) const override
    {
        expr->eval(f);
        return Flow::Normal;
    }
};

struct Declare final : Stmt
{
    struct Item
    {
        std::unique_ptr<Var> var;
        Type type = Type::Int;
        ExprPtr size, columns;
        ExprPtr init;
    };
    std::vector<Item> items;
    /** A global declared inside a proc takes its initial value only when nothing declared it before. */
    bool onlyNew = false;
    Flow exec(Frame& f) const override;
};

struct If final : Stmt
{
    ExprPtr condition;
    StmtPtr yes, no;
    Flow exec(Frame& f) const override;
};

struct While final : Stmt
{
    ExprPtr condition;
    StmtPtr body;
    bool bodyFirst = false;
    Flow exec(Frame& f) const override;
};

struct For final : Stmt
{
    std::vector<ExprPtr> init, step;
    std::unique_ptr<Declare> declare;
    ExprPtr condition;
    StmtPtr body;
    Flow exec(Frame& f) const override;
};

struct ForIn final : Stmt
{
    std::unique_ptr<Declare> declare;
    std::unique_ptr<Var> var;
    ExprPtr list;
    StmtPtr body;
    Flow exec(Frame& f) const override;
};

struct Switch final : Stmt
{
    ExprPtr value;
    /** Case values in order, null for default, each with the index of the first statement under it. */
    std::vector<std::pair<ExprPtr, size_t>> cases;
    std::unique_ptr<Block> body;
    Flow exec(Frame& f) const override;
};

struct Jump final : Stmt
{
    Flow flow = Flow::Break;
    Flow exec(Frame&) const override { return flow; }
};

struct Return final : Stmt
{
    ExprPtr value;
    Flow exec(Frame& f) const override;
};

struct ProcDef
{
    std::string name;
    bool global = false;
    Type returns = Type::None;
    struct Param
    {
        std::string name;
        Type type = Type::Int;
    };
    std::vector<Param> params;
    std::unique_ptr<Block> body;
    int slots = 0;
    int line = 0;
};

/** A callable proc. It keeps the script that defines it alive. */
struct Proc
{
    std::shared_ptr<Script> script;
    const ProcDef* def = nullptr;
};

struct ProcStmt final : Stmt
{
    ProcDef def;
    Flow exec(Frame& f) const override;
};

struct Script : std::enable_shared_from_this<Script>
{
    std::string filename;
    std::vector<StmtPtr> items;
    int slots = 0;
    /** Procs that are not global, visible to this script only. */
    std::map<std::string, const ProcDef*, std::less<>> locals;
};
} // namespace lila::mayacompat::mel
