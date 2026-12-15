#include "mayacompat/mel/Runtime.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <format>
#include <limits>
#include <utility>

namespace lila::mayacompat::mel
{
namespace parserimpl
{
bool letter(char c)
{
    return std::isalpha(static_cast<unsigned char>(c)) || c == '_' || static_cast<unsigned char>(c) >= 0x80;
}
bool digit(char c)
{
    return c >= '0' && c <= '9';
}
bool namey(char c)
{
    return letter(c) || digit(c);
}
/** Characters of an unquoted word in command syntax: node, attribute and component names, ranges and patterns. */
bool wordy(char c)
{
    return namey(c) || (c && std::string_view(".|:*?#@[]~%^!").find(c) != std::string_view::npos);
}

bool constant(std::string_view word, int& value)
{
    if (word == "true" || word == "on" || word == "yes")
        value = 1;
    else if (word == "false" || word == "off" || word == "no")
        value = 0;
    else
        return false;
    return true;
}

bool scalarType(std::string_view word, Type& t)
{
    if (word == "int")
        t = Type::Int;
    else if (word == "float")
        t = Type::Float;
    else if (word == "string")
        t = Type::String;
    else if (word == "vector")
        t = Type::Vector;
    else if (word == "matrix")
        t = Type::Matrix;
    else
        return false;
    return true;
}

/**
 * Scannerless, since what a character means depends on where it stands: `foo -a b.c[0]` is words in command syntax and
 * arithmetic in an expression.
 */
class Parser
{
public:
    Parser(const std::string& source, Script& script) : mSource(source), mScript(script)
    {
        for (size_t i = 0; i < source.size(); ++i)
            if (source[i] == '\n')
                mLines.push_back(i);
    }

    void parseScript()
    {
        Function top;
        mFunction = &top;
        top.scopes.emplace_back();
        for (space(); mPos < mSource.size(); space())
            if (StmtPtr s = statement())
                mScript.items.push_back(std::move(s));
        mScript.slots = top.slots;
    }

private:
    struct Binding
    {
        Value* global = nullptr;
        int slot = -1;
        Type type = Type::None; // None when assignment declared it
    };
    struct Function
    {
        std::vector<std::map<std::string, Binding, std::less<>>> scopes;
        int slots = 0;
        bool proc = false;
    };

    const std::string& mSource;
    Script& mScript;
    size_t mPos = 0;
    std::vector<size_t> mLines;
    Function* mFunction = nullptr;

    int lineAt(size_t pos) const { return int(std::lower_bound(mLines.begin(), mLines.end(), pos) - mLines.begin()) + 1; }
    int line() const { return lineAt(mPos); }

    [[noreturn]] void fail(const std::string& message) const { throw Error(mScript.filename, line(), message); }
    [[noreturn]] void syntaxError() const
    {
        const size_t end = std::min(mSource.find('\n', mPos), mSource.size());
        const std::string near = mSource.substr(std::min(mPos, mSource.size()), std::min<size_t>(end - std::min(mPos, end), 40));
        fail(near.empty() ? std::string("Syntax error.") : std::format("Syntax error near \"{}\".", near));
    }

    char at(size_t offset = 0) const { return mPos + offset < mSource.size() ? mSource[mPos + offset] : '\0'; }
    bool ended() const { return mPos >= mSource.size(); }

    void space()
    {
        while (!ended())
        {
            const char c = at();
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v')
                ++mPos;
            else if (c == '/' && at(1) == '/')
                mPos = std::min(mSource.find('\n', mPos), mSource.size());
            else if (c == '/' && at(1) == '*')
            {
                const size_t end = mSource.find("*/", mPos + 2);
                if (end == std::string::npos)
                    fail("Unterminated comment.");
                mPos = end + 2;
            }
            else if (c == '\\' && (at(1) == '\n' || at(1) == '\r'))
                ++mPos;
            else
                break;
        }
    }

    bool take(std::string_view token)
    {
        space();
        if (mSource.compare(mPos, token.size(), token) != 0)
            return false;
        mPos += token.size();
        return true;
    }
    void expect(std::string_view token)
    {
        if (!take(token))
            syntaxError();
    }

    /** The name starting here, not consumed. */
    std::string_view peekName()
    {
        space();
        if (!letter(at()))
            return {};
        size_t end = mPos;
        while (end < mSource.size() && namey(mSource[end]))
            ++end;
        return std::string_view(mSource).substr(mPos, end - mPos);
    }
    bool takeName(std::string_view name)
    {
        if (peekName() != name)
            return false;
        mPos += name.size();
        return true;
    }
    std::string name()
    {
        const std::string_view n = peekName();
        if (n.empty())
            syntaxError();
        mPos += n.size();
        return std::string(n);
    }

    char peekAfter(size_t pos)
    {
        const size_t saved = std::exchange(mPos, pos);
        space();
        const char c = at();
        mPos = saved;
        return c;
    }

    template <class T> std::unique_ptr<T> node(int line) const
    {
        auto n = std::make_unique<T>();
        n->line = line;
        return n;
    }
    ExprPtr literal(Value v) const
    {
        auto n = node<Literal>(line());
        n->value = std::move(v);
        return n;
    }

    // Scopes

    const Binding* lookup(std::string_view name) const
    {
        for (auto it = mFunction->scopes.rbegin(); it != mFunction->scopes.rend(); ++it)
            if (auto found = it->find(name); found != it->end())
                return &found->second;
        return nullptr;
    }
    bool atTop() const { return !mFunction->proc && mFunction->scopes.size() == 1; }

    Binding declare(const std::string& name, Type type)
    {
        auto& scope = mFunction->scopes.back();
        if (auto it = scope.find(name); it != scope.end())
        {
            if (it->second.type == Type::None)
                it->second.type = type;
            else if (type != Type::None && it->second.type != type)
                fail(std::format("Invalid redeclaration of variable \"${}\" as a different type.", name));
            return it->second;
        }
        Binding b;
        b.type = type;
        if (atTop())
            b.global = runtime().globalCell(name);
        else
            b.slot = mFunction->slots++;
        return scope[name] = b;
    }

    void bind(Var& v) const
    {
        if (const Binding* b = lookup(v.name))
        {
            v.global = b->global;
            v.slot = b->slot;
            v.loose = false;
        }
        else if (!mFunction->proc)
        {
            v.global = runtime().globalCell(v.name);
            v.loose = !atTop();
        }
    }

    /** Assigning to a name nothing declares declares it in the scope the assignment is in. */
    void declareByAssignment(Expr& target)
    {
        auto* v = dynamic_cast<Var*>(&target);
        if (auto* i = dynamic_cast<Index*>(&target))
            return declareByAssignment(*i->base);
        if (auto* c = dynamic_cast<Component*>(&target))
            return declareByAssignment(*c->base);
        if (!v || v->slot >= 0 || (v->global && !v->loose))
            return;
        if (!lookup(v->name) && (!v->loose || v->global->none()))
            declare(v->name, Type::None);
        bind(*v);
    }

    std::unique_ptr<Var> variable()
    {
        if (at() != '$')
            syntaxError();
        auto v = node<Var>(line());
        ++mPos;
        if (!letter(at()))
            syntaxError();
        v->name = name();
        bind(*v);
        return v;
    }

    // Expressions

    ExprPtr expression()
    {
        checkDepth();
        ExprPtr left = ternary();
        space();
        const int at0 = line();
        Op op = Op::Add;
        bool compound = true;
        if (at() == '=' && at(1) != '=')
        {
            compound = false;
            mPos += 1;
        }
        else if (at(1) == '=' && std::string_view("+-*/%^").find(at()) != std::string_view::npos && at())
        {
            switch (at())
            {
            case '+': op = Op::Add; break;
            case '-': op = Op::Sub; break;
            case '*': op = Op::Mul; break;
            case '/': op = Op::Div; break;
            case '%': op = Op::Mod; break;
            default: op = Op::Pow; break;
            }
            mPos += 2;
        }
        else
            return left;
        if (!dynamic_cast<Place*>(left.get()))
            syntaxError();
        auto a = node<Assign>(at0);
        a->value = expression();
        declareByAssignment(*left);
        a->target = std::move(left);
        a->compound = compound;
        a->op = op;
        return a;
    }

    ExprPtr ternary()
    {
        ExprPtr condition = disjunction();
        space();
        if (at() != '?')
            return condition;
        auto t = node<Ternary>(line());
        ++mPos;
        t->condition = std::move(condition);
        t->yes = expression();
        expect(":");
        t->no = expression();
        return t;
    }

    ExprPtr disjunction()
    {
        ExprPtr left = conjunction();
        while (take("||"))
        {
            auto l = node<Logical>(line());
            l->a = std::move(left);
            l->b = conjunction();
            left = std::move(l);
        }
        return left;
    }

    ExprPtr conjunction()
    {
        ExprPtr left = equality();
        while (take("&&"))
        {
            auto l = node<Logical>(line());
            l->both = true;
            l->a = std::move(left);
            l->b = equality();
            left = std::move(l);
        }
        return left;
    }

    ExprPtr join(Op op, ExprPtr a, ExprPtr b) const
    {
        auto n = node<Binary>(a->line);
        n->op = op;
        n->a = std::move(a);
        n->b = std::move(b);
        return n;
    }

    ExprPtr equality()
    {
        ExprPtr left = relation();
        for (;;)
        {
            if (take("=="))
                left = join(Op::Eq, std::move(left), relation());
            else if (take("!="))
                left = join(Op::Ne, std::move(left), relation());
            else
                return left;
        }
    }

    ExprPtr relation()
    {
        ExprPtr left = sum();
        for (;;)
        {
            space();
            const char c = at(), d = at(1);
            // >> closes a vector.
            if ((c != '<' && c != '>') || c == d)
                return left;
            mPos += d == '=' ? 2 : 1;
            const Op op = c == '<' ? (d == '=' ? Op::Le : Op::Lt) : (d == '=' ? Op::Ge : Op::Gt);
            left = join(op, std::move(left), sum());
        }
    }

    ExprPtr sum()
    {
        ExprPtr left = product();
        for (;;)
        {
            space();
            const char c = at();
            if ((c != '+' && c != '-') || at(1) == '=')
                return left;
            ++mPos;
            left = join(c == '+' ? Op::Add : Op::Sub, std::move(left), product());
        }
    }

    ExprPtr product()
    {
        ExprPtr left = unary();
        for (;;)
        {
            space();
            const char c = at();
            if ((c != '*' && c != '/' && c != '%' && c != '^') || at(1) == '=')
                return left;
            ++mPos;
            left = join(c == '*' ? Op::Mul : c == '/' ? Op::Div : c == '%' ? Op::Mod : Op::Pow, std::move(left), unary());
        }
    }

    ExprPtr unary()
    {
        space();
        const int at0 = line();
        const char c = at();
        if (c == '!' && at(1) != '=')
        {
            ++mPos;
            auto n = node<Not>(at0);
            n->of = unary();
            return n;
        }
        if ((c == '+' && at(1) == '+') || (c == '-' && at(1) == '-'))
        {
            mPos += 2;
            return step(unary(), c == '+' ? 1 : -1, true);
        }
        if (c == '-' || c == '+')
        {
            ++mPos;
            if (c == '+')
                return unary();
            auto n = node<Negate>(at0);
            n->of = unary();
            return n;
        }
        Type type;
        if (takeCast(type))
        {
            auto n = node<Cast>(at0);
            n->to = type;
            n->of = unary();
            return n;
        }
        return postfix(primary());
    }

    /** "(type)" or "(type[])", but not a parenthesised call like (float($x)). */
    bool takeCast(Type& type)
    {
        if (at() != '(')
            return false;
        const size_t saved = mPos++;
        const std::string word(peekName());
        if (scalarType(word, type))
        {
            mPos += word.size();
            space();
            if (at() == '[' && peekAfter(mPos + 1) == ']')
            {
                take("[");
                take("]");
                type = arrayOf(type);
            }
            if (take(")"))
                return true;
        }
        mPos = saved;
        return false;
    }

    ExprPtr step(ExprPtr target, int by, bool prefix)
    {
        if (!dynamic_cast<Place*>(target.get()))
            syntaxError();
        auto s = node<Step>(target->line);
        declareByAssignment(*target);
        s->target = std::move(target);
        s->by = by;
        s->prefix = prefix;
        return s;
    }

    ExprPtr subscript(ExprPtr base)
    {
        auto i = node<Index>(line());
        ++mPos;
        i->base = std::move(base);
        i->index = expression();
        expect("]");
        return i;
    }

    /** Subscripts, components and ++/--. An adjacent one only, in command syntax, where a space starts the next argument. */
    ExprPtr postfix(ExprPtr e, bool adjacent = false)
    {
        for (;;)
        {
            if (!adjacent)
                space();
            const char c = at();
            auto* index = dynamic_cast<Index*>(e.get());
            if (c == '[' && index && !index->column)
            {
                ++mPos;
                index->column = expression();
                expect("]");
            }
            else if (c == '[' && !index)
                e = subscript(std::move(e));
            else if (c == '.' && (at(1) == 'x' || at(1) == 'y' || at(1) == 'z') && !namey(at(2)))
            {
                auto n = node<Component>(line());
                n->axis = at(1) - 'x';
                n->base = std::move(e);
                mPos += 2;
                e = std::move(n);
            }
            else if (!adjacent && ((c == '+' && at(1) == '+') || (c == '-' && at(1) == '-')) && dynamic_cast<Place*>(e.get()))
            {
                mPos += 2;
                e = step(std::move(e), c == '+' ? 1 : -1, false);
            }
            else
                return e;
        }
    }

    ExprPtr primary()
    {
        space();
        const char c = at();
        if (c == '$')
            return variable();
        if (c == '"')
            return literal(Value(string()));
        if (digit(c) || (c == '.' && digit(at(1))))
            return literal(number());
        if (c == '(')
        {
            ++mPos;
            ExprPtr e = expression();
            expect(")");
            return e;
        }
        if (c == '`')
            return backtick();
        if (c == '{')
            return arrayLiteral();
        if (c == '<' && at(1) == '<')
            return vectorLiteral();
        if (letter(c))
            return named();
        syntaxError();
    }

    ExprPtr named()
    {
        const std::string word(peekName());
        if (word == "catch" || word == "catchQuiet")
        {
            auto n = node<Catch>(line());
            mPos += word.size();
            n->quiet = word == "catchQuiet";
            space();
            // catch takes an expression or a backtick command, with or without parentheses.
            n->of = at() == '(' ? primary() : unary();
            return n;
        }
        Type type;
        if (scalarType(word, type) && peekAfter(mPos + word.size()) == '(')
        {
            auto n = node<Cast>(line());
            mPos += word.size();
            n->to = type;
            n->of = primary();
            return n;
        }
        if (peekAfter(mPos + word.size()) == '(')
            return functionCall();
        int value = 0;
        if (constant(word, value))
        {
            mPos += word.size();
            return literal(Value(value));
        }
        syntaxError();
    }

    ExprPtr functionCall()
    {
        auto call = node<CallExpr>(line());
        call->name = name();
        expect("(");
        if (!take(")"))
        {
            do
            {
                Argument a;
                a.value = expression();
                call->args.push_back(std::move(a));
            } while (take(","));
            expect(")");
        }
        return call;
    }

    ExprPtr backtick()
    {
        const int at0 = line();
        ++mPos;
        space();
        ExprPtr e;
        if (letter(at()) && !startsCatch())
            e = commandOrCall(true);
        else
            e = expression();
        take(";");
        space();
        if (at() != '`')
            throw Error(mScript.filename, at0, "Unterminated backtick.");
        ++mPos;
        return e;
    }

    bool startsCatch()
    {
        const std::string_view n = peekName();
        return n == "catch" || n == "catchQuiet";
    }

    ExprPtr arrayLiteral()
    {
        auto n = node<ArrayLiteral>(line());
        ++mPos;
        if (take("}"))
            return n;
        do
        {
            space();
            if (at() == '}')
                break;
            n->items.push_back(expression());
        } while (take(","));
        expect("}");
        return n;
    }

    ExprPtr vectorLiteral()
    {
        auto n = node<VectorLiteral>(line());
        mPos += 2;
        n->rows.emplace_back();
        for (;;)
        {
            n->rows.back().push_back(expression());
            if (take(">>"))
                break;
            if (take(";"))
                n->rows.emplace_back();
            else
                expect(",");
        }
        for (const auto& row : n->rows)
            if (row.size() != n->rows[0].size())
                fail("The rows of a matrix must be the same length.");
        return n;
    }

    std::string string()
    {
        const int at0 = line();
        std::string out;
        for (++mPos; !ended(); ++mPos)
        {
            char c = at();
            if (c == '"')
            {
                ++mPos;
                return out;
            }
            if (c == '\\' && mPos + 1 < mSource.size())
            {
                c = mSource[++mPos];
                if (c == '\r' && at(1) == '\n')
                    ++mPos;
                if (c == '\n' || c == '\r')
                    continue;
                c = c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c;
            }
            out += c;
        }
        throw Error(mScript.filename, at0, "Unterminated string.");
    }

    /** Length of the number starting here, or 0. `isFloat` says which kind. */
    size_t numberLength(bool& isFloat) const
    {
        size_t i = 0;
        isFloat = false;
        if (at() == '0' && (at(1) == 'x' || at(1) == 'X') && std::isxdigit(static_cast<unsigned char>(at(2))))
        {
            for (i = 2; std::isxdigit(static_cast<unsigned char>(at(i)));)
                ++i;
            return i;
        }
        while (digit(at(i)))
            ++i;
        if (at(i) == '.')
        {
            isFloat = true;
            ++i;
            while (digit(at(i)))
                ++i;
        }
        if (at(i) == 'e' || at(i) == 'E')
        {
            size_t e = i + 1;
            if (at(e) == '+' || at(e) == '-')
                ++e;
            if (digit(at(e)))
            {
                isFloat = true;
                while (digit(at(e)))
                    ++e;
                i = e;
            }
        }
        return i;
    }

    Value number()
    {
        bool isFloat = false;
        const size_t length = numberLength(isFloat);
        const std::string text = mSource.substr(mPos, length);
        mPos += length;
        if (isFloat)
            return std::strtod(text.c_str(), nullptr);
        const bool hex = text.size() > 1 && (text[1] == 'x' || text[1] == 'X');
        const unsigned long long i = std::strtoull(text.c_str(), nullptr, hex ? 16 : 10);
        if (hex)
            return int32_t(uint32_t(i));
        if (i > (unsigned long long)(std::numeric_limits<int32_t>::max()))
            return std::strtod(text.c_str(), nullptr);
        return int32_t(i);
    }

    // Command syntax

    /** The position after the parenthesis matching the one at pos, or npos. */
    size_t closing(size_t pos) const
    {
        int depth = 0;
        for (; pos < mSource.size(); ++pos)
        {
            const char c = mSource[pos];
            const char d = pos + 1 < mSource.size() ? mSource[pos + 1] : '\0';
            if (c == '"')
            {
                for (++pos; pos < mSource.size() && mSource[pos] != '"'; ++pos)
                    if (mSource[pos] == '\\')
                        ++pos;
            }
            else if (c == '/' && d == '/')
                pos = std::min(mSource.find('\n', pos), mSource.size());
            else if (c == '/' && d == '*')
                pos = std::min(mSource.find("*/", pos + 2), mSource.size() - 1) + 1;
            else if (c == '(')
                ++depth;
            else if (c == ')' && --depth == 0)
                return pos + 1;
        }
        return std::string::npos;
    }

    /** Whether an operator no command argument can begin with comes next. */
    bool operatorAt(size_t pos)
    {
        const size_t saved = std::exchange(mPos, pos);
        space();
        const char c = at(), d = at(1);
        mPos = saved;
        switch (c)
        {
        case '+':
        case '>': return true;
        case '<': return d != '<';
        case '-':
        case '/': return d == ' ';
        case '=':
        case '!': return d == '=';
        case '&':
        case '|': return d == c;
        default: return false;
        }
    }

    /**
     * A command, or a call when the name is followed by one parenthesised list and nothing else: `foo ($a) ($b)` and
     * `foo ($a + ".tx") 5` are commands with parenthesised arguments.
     */
    ExprPtr commandOrCall(bool inBacktick)
    {
        const size_t after = mPos + peekName().size();
        if (peekAfter(after) == '(')
        {
            const size_t saved = std::exchange(mPos, after);
            space();
            const size_t end = closing(mPos);
            mPos = saved;
            if (end == std::string::npos)
                fail("Unbalanced parenthesis.");
            const char c = peekAfter(end);
            if (c == ';' || c == '\0' || c == '}' || (c == '`' && inBacktick))
                return functionCall();
            if (operatorAt(end))
                return expression();
        }
        auto call = node<CallExpr>(line());
        call->name = name();
        arguments(*call, inBacktick);
        return call;
    }

    void arguments(CallExpr& call, bool inBacktick)
    {
        for (;;)
        {
            space();
            const char c = at();
            if (ended() || c == ';' || c == ')' || c == '}' || (c == '`' && inBacktick))
                return;
            call.args.push_back(argument());
        }
    }

    Argument argument()
    {
        Argument a;
        const char c = at();
        if (c == '-' && (at(1) == ' ' || at(1) == '\t'))
        {
            // "- d" is "-d".
            size_t next = mPos + 1;
            while (next < mSource.size() && (mSource[next] == ' ' || mSource[next] == '\t'))
                ++next;
            mPos = next - 1;
        }
        if (c == '-' && letter(at(1)))
        {
            ++mPos;
            a.kind = Argument::Flag;
            a.text = "-" + std::string(peekName());
            mPos += a.text.size() - 1;
            a.value = literal(Value(a.text));
            return a;
        }
        const size_t sign = c == '-' || c == '+' ? 1 : 0;
        if (digit(at(sign)) || (at(sign) == '.' && digit(at(sign + 1))))
        {
            const size_t saved = mPos;
            mPos += sign;
            bool isFloat = false;
            const size_t length = numberLength(isFloat);
            if (!wordy(at(length)))
            {
                Value v = number();
                a.value = literal(c == '-' ? negate(v) : v);
                return a;
            }
            // "1:10" and the like are words.
            mPos = saved;
            return word(sign);
        }
        if (sign)
        {
            if (c != '-' || !(at(1) == '$' || at(1) == '(' || at(1) == '`'))
                syntaxError();
            ++mPos;
            auto n = node<Negate>(line());
            n->of = commandOperand();
            a.value = std::move(n);
            return a;
        }
        if (c == '!' && (at(1) == '$' || at(1) == '(' || at(1) == '`'))
        {
            ++mPos;
            auto n = node<Not>(line());
            n->of = commandOperand();
            a.value = std::move(n);
            return a;
        }
        if (c == '$' || c == '"' || c == '(' || c == '`' || c == '{' || (c == '<' && at(1) == '<'))
        {
            a.value = commandOperand();
            return a;
        }
        if (wordy(c) || c == '/')
            return word(0);
        syntaxError();
    }

    ExprPtr commandOperand()
    {
        Type type;
        if (takeCast(type))
        {
            auto n = node<Cast>(line());
            n->to = type;
            space();
            n->of = commandOperand();
            return n;
        }
        const char c = at();
        ExprPtr e = primary();
        return c == '"' || c == '{' || c == '<' ? std::move(e) : postfix(std::move(e), true);
    }

    Argument word(size_t sign)
    {
        Argument a;
        a.kind = Argument::Word;
        const size_t begin = mPos;
        mPos += sign;
        while (wordy(at()) || (at() == '/' && at(1) != '/' && at(1) != '*') || (at() == '-' && namey(at(1)) && mSource[mPos - 1] == ':'))
            ++mPos;
        a.text = (sign ? "-" : "") + mSource.substr(begin + sign, mPos - begin - sign);
        if (a.text.empty())
            syntaxError();
        int value = 0;
        a.value = literal(constant(a.text, value) ? Value(value) : Value(a.text));
        return a;
    }

    // Statements

    void checkDepth() const
    {
        if (stackLow())
            fail("The script is nested too deeply.");
    }

    void endStatement()
    {
        space();
        if (ended() || at() == '}')
            return;
        expect(";");
    }

    StmtPtr statement()
    {
        checkDepth();
        space();
        const int at0 = line();
        if (at() == ';')
        {
            ++mPos;
            return nullptr;
        }
        if (at() == '{')
            return block();
        if (at() == '\0' && !ended())
            syntaxError();

        const std::string word(peekName());
        Type type;
        if (word.empty() || startsCatch())
            return expressionStatement(at0);
        if (word == "if")
            return ifStatement();
        if (word == "for")
            return forStatement();
        if (word == "while")
            return whileStatement();
        if (word == "do")
            return doStatement();
        if (word == "switch")
            return switchStatement();
        if (word == "break" || word == "continue")
        {
            mPos += word.size();
            auto j = node<Jump>(at0);
            j->flow = word == "break" ? Flow::Break : Flow::Continue;
            endStatement();
            return j;
        }
        if (word == "return")
        {
            mPos += word.size();
            auto r = node<Return>(at0);
            space();
            if (at() != ';' && at() != '}' && !ended())
                r->value = expression();
            endStatement();
            return r;
        }
        if (word == "global")
        {
            mPos += word.size();
            if (peekName() == "proc")
                return proc(true);
            const std::string t(peekName());
            if (!scalarType(t, type))
                syntaxError();
            mPos += t.size();
            auto d = declaration(type, true);
            endStatement();
            return d;
        }
        if (word == "proc")
            return proc(false);
        if (scalarType(word, type) && peekAfter(mPos + word.size()) == '$')
        {
            mPos += word.size();
            auto d = declaration(type, false);
            endStatement();
            return d;
        }
        int value = 0;
        if ((scalarType(word, type) && peekAfter(mPos + word.size()) == '(') || constant(word, value))
            return expressionStatement(at0);
        if (word == "else" || word == "case" || word == "default" || word == "in")
            syntaxError();

        auto s = node<ExprStmt>(at0);
        s->expr = commandOrCall(false);
        endStatement();
        return s;
    }

    StmtPtr expressionStatement(int at0)
    {
        auto s = node<ExprStmt>(at0);
        s->expr = expression();
        endStatement();
        return s;
    }

    std::unique_ptr<Block> block()
    {
        auto b = node<Block>(line());
        expect("{");
        mFunction->scopes.emplace_back();
        b->first = mFunction->slots;
        for (space(); at() != '}'; space())
        {
            if (ended())
                throw Error(mScript.filename, b->line, "Missing } for this block.");
            if (StmtPtr s = statement())
                b->items.push_back(std::move(s));
        }
        ++mPos;
        mFunction->scopes.pop_back();
        b->last = mFunction->slots;
        return b;
    }

    /** A control statement's body: a block, or one statement sharing the scope around it. */
    StmtPtr body()
    {
        space();
        if (at() == '{')
            return block();
        auto b = node<Block>(line());
        if (StmtPtr s = statement())
            b->items.push_back(std::move(s));
        return b;
    }

    ExprPtr condition()
    {
        expect("(");
        ExprPtr e = expression();
        expect(")");
        return e;
    }

    StmtPtr ifStatement()
    {
        auto s = node<If>(line());
        takeName("if");
        s->condition = condition();
        s->yes = body();
        if (takeName("else"))
            s->no = body();
        return s;
    }

    StmtPtr whileStatement()
    {
        auto s = node<While>(line());
        takeName("while");
        s->condition = condition();
        s->body = body();
        return s;
    }

    StmtPtr doStatement()
    {
        auto s = node<While>(line());
        takeName("do");
        s->bodyFirst = true;
        s->body = body();
        if (!takeName("while"))
            syntaxError();
        s->condition = condition();
        endStatement();
        return s;
    }

    StmtPtr forStatement()
    {
        const int at0 = line();
        takeName("for");
        expect("(");
        std::unique_ptr<Declare> declared;
        std::vector<ExprPtr> init;
        Type type;
        const std::string word(peekName());
        if (scalarType(word, type) && peekAfter(mPos + word.size()) == '$')
        {
            mPos += word.size();
            declared = declaration(type, false);
            if (declared->items.size() == 1 && !declared->items[0].init && takeName("in"))
            {
                auto var = node<Var>(at0);
                var->name = declared->items[0].var->name;
                bind(*var);
                return forIn(at0, std::move(declared), std::move(var));
            }
        }
        else if (space(); at() == '$')
        {
            const size_t saved = mPos;
            auto var = variable();
            if (takeName("in"))
            {
                declareByAssignment(*var);
                return forIn(at0, nullptr, std::move(var));
            }
            mPos = saved;
        }

        auto s = node<For>(at0);
        if (!declared && !take(";"))
        {
            do
                init.push_back(expression());
            while (take(","));
            expect(";");
        }
        else if (declared)
            expect(";");
        s->declare = std::move(declared);
        s->init = std::move(init);
        if (!take(";"))
        {
            s->condition = expression();
            expect(";");
        }
        if (!take(")"))
        {
            do
                s->step.push_back(expression());
            while (take(","));
            expect(")");
        }
        s->body = body();
        return s;
    }

    StmtPtr forIn(int at0, std::unique_ptr<Declare> declared, std::unique_ptr<Var> var)
    {
        auto s = node<ForIn>(at0);
        s->declare = std::move(declared);
        s->var = std::move(var);
        s->list = expression();
        expect(")");
        s->body = body();
        return s;
    }

    StmtPtr switchStatement()
    {
        auto s = node<Switch>(line());
        takeName("switch");
        s->value = condition();
        expect("{");
        s->body = node<Block>(line());
        s->body->first = mFunction->slots;
        mFunction->scopes.emplace_back();
        for (space(); at() != '}'; space())
        {
            if (ended())
                throw Error(mScript.filename, s->line, "Missing } for this block.");
            if (takeName("case"))
            {
                ExprPtr value = disjunction();
                expect(":");
                s->cases.emplace_back(std::move(value), s->body->items.size());
            }
            else if (peekName() == "default" && peekAfter(mPos + 7) == ':')
            {
                takeName("default");
                expect(":");
                s->cases.emplace_back(nullptr, s->body->items.size());
            }
            else if (StmtPtr inner = statement())
                s->body->items.push_back(std::move(inner));
        }
        ++mPos;
        mFunction->scopes.pop_back();
        s->body->last = mFunction->slots;
        return s;
    }

    std::unique_ptr<Declare> declaration(Type base, bool global)
    {
        auto d = node<Declare>(line());
        d->onlyNew = global && mFunction->proc;
        do
        {
            space();
            if (at() != '$')
                syntaxError();
            ++mPos;
            Declare::Item item;
            item.type = base;
            item.var = node<Var>(line());
            item.var->name = name();
            if (take("["))
            {
                if (!take("]"))
                {
                    item.size = expression();
                    expect("]");
                }
                if (base != Type::Matrix)
                    item.type = arrayOf(base);
                else if (take("["))
                {
                    item.columns = expression();
                    expect("]");
                }
            }
            // Before the name is in scope, so `int $x = $x` reads the outer one.
            space();
            if (at() == '=' && at(1) != '=')
            {
                ++mPos;
                item.init = expression();
            }
            if (global)
            {
                Binding b;
                b.global = runtime().globalCell(item.var->name);
                b.type = item.type;
                mFunction->scopes.back()[item.var->name] = b;
            }
            else
                declare(item.var->name, item.type);
            bind(*item.var);
            d->items.push_back(std::move(item));
        } while (take(","));
        return d;
    }

    StmtPtr proc(bool global)
    {
        auto s = node<ProcStmt>(line());
        takeName("proc");
        ProcDef& def = s->def;
        def.global = global;
        def.line = line();
        std::string word = name();
        Type type;
        if (scalarType(word, type))
        {
            if (take("["))
            {
                expect("]");
                type = arrayOf(type);
            }
            def.returns = type;
            word = name();
        }
        def.name = word;

        Function function;
        function.proc = true;
        function.scopes.emplace_back();
        Function* outer = std::exchange(mFunction, &function);
        expect("(");
        if (!take(")"))
        {
            do
            {
                ProcDef::Param p;
                if (!scalarType(name(), p.type))
                    syntaxError();
                space();
                if (at() != '$')
                    syntaxError();
                ++mPos;
                p.name = name();
                int brackets = 0;
                for (; take("["); ++brackets)
                {
                    if (!take("]"))
                    {
                        expression();
                        expect("]");
                    }
                }
                if (brackets && p.type != Type::Matrix)
                    p.type = arrayOf(p.type);
                declare(p.name, p.type);
                def.params.push_back(std::move(p));
            } while (take(","));
            expect(")");
        }
        space();
        if (at() != '{')
            syntaxError();
        def.body = block();
        def.slots = function.slots;
        mFunction = outer;
        return s;
    }
};
} // namespace parserimpl

std::shared_ptr<Script> parse(const std::string& source, const std::string& filename)
{
    auto script = std::make_shared<Script>();
    script->filename = filename;
    parserimpl::Parser(source, *script).parseScript();
    return script;
}
} // namespace lila::mayacompat::mel
