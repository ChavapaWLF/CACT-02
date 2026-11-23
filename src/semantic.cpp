#include "semantic.h"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using P = CACT2Parser;
using Rule = antlr4::ParserRuleContext;
using Token = antlr4::Token;
using Node = antlr4::tree::TerminalNode;

[[noreturn]] void fail(Token* token, const std::string& message) {
    throw SourceError(token->getLine(), token->getCharPositionInLine(), message);
}

struct Type {
    std::string base;
    std::vector<size_t> dims{}; // Zero denotes the omitted outer extent of a parameter.

    bool scalar(const std::string& name) const { return dims.empty() && base == name; }
    bool numeric() const { return dims.empty() && base != "bool" && base != "void"; }

    std::string name() const {
        std::string result = base;
        for (auto d : dims) result += "[" + (d ? std::to_string(d) : "") + "]";
        return result;
    }

    bool accepts(const Type& actual) const {
        if (base != actual.base || dims.size() != actual.dims.size()) return false;
        for (size_t i = 0; i < dims.size(); ++i) {
            if (dims[i] != 0 && dims[i] != actual.dims[i]) return false;
        }
        return true;
    }
};

void expect(const Type& wanted, const Type& actual, Token* token) {
    if (!wanted.accepts(actual)) {
        fail(token, "expected " + wanted.name() + ", found " + actual.name());
    }
}

int32_t integer(Token* token, const std::string& sign = "") {
    const std::string text = sign + token->getText();
    char* end;
    const auto value = std::strtoll(text.c_str(), &end, 0);
    if (*end || value < INT32_MIN || value > INT32_MAX) {
        fail(token, "integer literal out of range: " + text);
    }
    return static_cast<int32_t>(value);
}

Type declaredType(const std::string& base, const std::vector<Node*>& extents) {
    Type type{base};
    size_t product = 1;
    for (auto node : extents) {
        const auto d = integer(node->getSymbol());
        if (d <= 0) fail(node->getSymbol(), "array extent must be positive");
        if (product > std::numeric_limits<size_t>::max() / d) {
            fail(node->getSymbol(), "array size is too large");
        }
        type.dims.push_back(d);
        product *= d;
    }
    return type;
}

struct Literal {
    Type type;
    std::string value;
};

Literal literal(Token* token, const std::string& sign = "") {
    std::string text = token->getText();
    if (token->getType() == P::IntConst) {
        return {{"int"}, std::to_string(integer(token, sign))};
    }
    if (token->getType() == P::FloatConst) {
        bool single = text.back() == 'f' || text.back() == 'F';
        if (single) text.pop_back();
        text = sign + text;
        const double value = single ? std::strtof(text.c_str(), nullptr)
                                    : std::strtod(text.c_str(), nullptr);
        if (!std::isfinite(value)) fail(token, "floating literal out of range");
        std::ostringstream out;
        out << std::setprecision(std::numeric_limits<double>::max_digits10) << value;
        return {{single ? "float" : "double"}, out.str()};
    }
    if (token->getType() == P::CharConst) {
        static const std::map<char, char> escapes = {
            {'n', '\n'}, {'t', '\t'}, {'\\', '\\'}, {'\'', '\''}, {'"', '"'}, {'0', '\0'}
        };
        int code = text[1] == '\\' ? escapes.at(text[2]) : text[1];
        return {{"char"}, std::to_string(sign == "-" ? -code : code)};
    }
    if (!sign.empty()) fail(token, "a boolean literal cannot have a sign");
    return {{"bool"}, text};
}

using Initializer = std::vector<std::pair<size_t, std::string>>;

void initScalar(P::ConstInitValContext* ctx, const Type& type, size_t offset, Initializer& values) {
    auto exp = ctx->constExp();
    if (!exp) fail(ctx->getStart(), "expected a scalar initializer");
    auto number = exp->number()->getStart();
    auto value = literal(number, exp->getStart() == number ? "" : exp->getStart()->getText());
    expect({type.base}, value.type, number);
    values.emplace_back(offset, value.value);
}

// Only the outermost list may flatten all dimensions. A nested list describes
// exactly one subarray at each level, even when it leaves trailing elements zero.
void initArray(P::ConstInitValContext* ctx, const Type& type, size_t depth, size_t offset,
               size_t capacity, Initializer& values) {
    if (ctx->constExp()) fail(ctx->getStart(), "array initializer requires braces");
    const auto items = ctx->constInitVal();
    const auto extent = type.dims[depth];
    const bool flat = depth + 1 == type.dims.size() ||
                      (depth == 0 && !items.empty() && items.front()->constExp());
    const auto limit = flat ? capacity : extent;
    if (items.size() > limit) fail(items[limit]->getStart(), "too many array initializers");
    const auto stride = capacity / extent;
    for (size_t i = 0; i < items.size(); ++i) {
        if (flat) initScalar(items[i], type, offset + i, values);
        else initArray(items[i], type, depth + 1, offset + i * stride, stride, values);
    }
}

struct Symbol {
    Type type;
    std::string slot;
    bool constant;
    std::optional<size_t> arrayParam;
};

struct Parameter {
    Type type;
    std::optional<size_t> arrayParam;
};

struct Signature {
    Type result;
    std::vector<Parameter> params;
};

struct ArrayWrites {
    bool written = false;
    std::vector<size_t> callers;
};

class Frontend {
public:
    std::string compile(P::CompUnitContext* tree);

private:
    using Scope = std::unordered_map<std::string, Symbol>;
    std::vector<Scope> scopes{1};
    std::unordered_map<std::string, Signature> functions;
    std::ostringstream globals, code;
    Type result{"void"};
    size_t nextSlot = 0, nextLabel = 0;
    std::vector<std::pair<std::string, std::string>> loops; // continue, break
    std::vector<ArrayWrites> writes;
    std::vector<std::pair<size_t, Token*>> constArguments;

    void emit(const std::string& instruction) { code << "  " << instruction << '\n'; }
    std::string label() { return "L" + std::to_string(nextLabel++); }
    Symbol bind(Node* id, Type type, bool constant, std::optional<size_t> arrayParam = {});
    void checkConstArguments();
    void declaration(P::DeclContext* ctx);
    void define(Node* id, const Type& type, bool constant, P::ConstInitValContext* init);
    void function(P::FuncDefContext* ctx);
    bool block(P::BlockContext* ctx);
    bool statement(P::StmtContext* ctx);
    Type call(P::FuncCallContext* ctx);
    Symbol address(P::LValContext* ctx);
    Type expression(Rule* ctx, Symbol* origin = nullptr);
    Type binary(Rule* ctx, Rule* left, const std::string& op, Rule* right);
    Type push(const Literal& value);
};

std::string Frontend::compile(P::CompUnitContext* tree) {
    for (const std::string base : {"int", "float", "double", "char", "bool"}) {
        Parameter value{{base}, {}};
        functions.emplace("print_" + base, Signature{{"void"}, {value}});
        if (base != "bool") functions.emplace("get_" + base, Signature{{base}, {}});
    }
    // The separate decl() and funcDef() lists lose their interleaving in the source.
    for (auto child : tree->children) {
        if (auto decl = dynamic_cast<P::DeclContext*>(child)) declaration(decl);
        else if (auto def = dynamic_cast<P::FuncDefContext*>(child)) function(def);
    }
    if (!functions.count("main")) fail(tree->EOF()->getSymbol(), "missing int main()");
    checkConstArguments();
    return "cact-ir 1\n" + globals.str() + code.str();
}

// Array arguments alias the caller's storage. Propagate writes along forwarding
// calls, including recursive calls that permute parameters.
void Frontend::checkConstArguments() {
    std::vector<size_t> pending;
    for (size_t i = 0; i < writes.size(); ++i) {
        if (writes[i].written) pending.push_back(i);
    }
    while (!pending.empty()) {
        const auto callee = pending.back();
        pending.pop_back();
        for (auto caller : writes[callee].callers) {
            if (!writes[caller].written) {
                writes[caller].written = true;
                pending.push_back(caller);
            }
        }
    }
    for (const auto& [param, token] : constArguments) {
        if (writes[param].written) fail(token, "function may write to a constant array argument");
    }
}

Symbol Frontend::bind(Node* id, Type type, bool constant, std::optional<size_t> arrayParam) {
    const auto name = id->getText();
    const std::string slot = scopes.size() == 1 ? "@" + name :
                             "%" + std::to_string(nextSlot++) + "_" + name;
    Symbol symbol{std::move(type), slot, constant, arrayParam};
    if (!scopes.back().emplace(name, symbol).second) {
        fail(id->getSymbol(), "redeclaration of '" + name + "' in the same scope");
    }
    return symbol;
}

void Frontend::declaration(P::DeclContext* ctx) {
    if (auto decl = ctx->constDecl()) {
        for (auto def : decl->constDef()) {
            define(def->Ident(), declaredType(decl->bType()->getText(), def->IntConst()),
                   true, def->constInitVal());
        }
    } else {
        auto vars = ctx->varDecl();
        for (auto def : vars->varDef()) {
            define(def->Ident(), declaredType(vars->bType()->getText(), def->IntConst()),
                   false, def->constInitVal());
        }
    }
}

void Frontend::define(Node* id, const Type& type, bool constant, P::ConstInitValContext* init) {
    auto symbol = bind(id, type, constant);
    Initializer values;
    if (init) {
        if (type.dims.empty()) initScalar(init, type, 0, values);
        else {
            size_t capacity = 1;
            for (auto d : type.dims) capacity *= d;
            initArray(init, type, 0, 0, capacity, values);
        }
    }
    auto& out = scopes.size() == 1 ? globals : code;
    out << (scopes.size() == 1 ? "global " : "  local ") << symbol.slot << ' '
        << type.name() << (constant ? " const" : " var");
    for (const auto& [index, value] : values) out << ' ' << index << '=' << value;
    out << '\n';
}

void Frontend::function(P::FuncDefContext* ctx) {
    const auto name = ctx->Ident()->getText();
    result = {ctx->funcType()->getText()};
    Signature signature{result, {}};
    scopes.emplace_back();
    nextSlot = nextLabel = 0;
    code << "func " << name << ' ' << result.name();
    if (auto list = ctx->funcFParams()) {
        for (auto param : list->funcFParam()) {
            auto type = declaredType(param->bType()->getText(), param->IntConst());
            // bType Ident '[' ']' ... is the only omitted dimension in the grammar.
            if (param->children.size() >= 4 && param->children[3]->getText() == "]") {
                type.dims.insert(type.dims.begin(), 0);
            }
            std::optional<size_t> arrayParam;
            if (!type.dims.empty()) {
                arrayParam = writes.size();
                writes.emplace_back();
            }
            auto symbol = bind(param->Ident(), type, false, arrayParam);
            signature.params.push_back({type, arrayParam});
            code << ' ' << symbol.slot << ' ' << type.name();
        }
    }
    code << '\n';
    if (name == "main" && (!result.scalar("int") || !signature.params.empty())) {
        fail(ctx->Ident()->getSymbol(), "main must have signature int main()");
    }
    // Register before traversing the body so a function can call itself.
    if (!functions.emplace(name, std::move(signature)).second) {
        fail(ctx->Ident()->getSymbol(), "redefinition of function '" + name + "'");
    }
    bool returns = block(ctx->block());
    if (!returns) {
        if (!result.scalar("void")) fail(ctx->block()->getStop(), "a path in '" + name + "' has no return");
        emit("ret");
    }
    code << "end\n";
    scopes.pop_back();
}

bool Frontend::block(P::BlockContext* ctx) {
    bool returns = false;
    for (auto item : ctx->blockItem()) {
        if (auto decl = item->decl()) declaration(decl);
        else if (statement(item->stmt())) returns = true;
    }
    return returns;
}

bool Frontend::statement(P::StmtContext* ctx) {
    auto start = ctx->getStart();
    const auto keyword = start->getText();
    if (auto nested = ctx->block()) {
        scopes.emplace_back();
        bool returns = block(nested);
        scopes.pop_back();
        return returns;
    }
    if (keyword == "return") {
        if (auto exp = ctx->exp()) {
            if (result.scalar("void")) fail(start, "void function cannot return an expression");
            expect(result, expression(exp), exp->getStart());
        } else if (!result.scalar("void")) fail(start, "missing return value");
        emit("ret");
        return true;
    }
    if (keyword == "if") {
        const auto otherwise = label();
        expect({"bool"}, expression(ctx->cond()), ctx->cond()->getStart());
        emit("brfalse " + otherwise);
        bool thenReturns = statement(ctx->stmt(0));
        if (ctx->stmt().size() == 1) {
            emit("label " + otherwise);
            return false;
        }
        const auto end = label();
        if (!thenReturns) emit("jump " + end);
        emit("label " + otherwise);
        bool elseReturns = statement(ctx->stmt(1));
        if (!thenReturns) emit("label " + end);
        return thenReturns && elseReturns;
    }
    if (keyword == "while") {
        const auto head = label(), end = label();
        emit("label " + head);
        expect({"bool"}, expression(ctx->cond()), ctx->cond()->getStart());
        emit("brfalse " + end);
        loops.emplace_back(head, end);
        statement(ctx->stmt(0));
        loops.pop_back();
        emit("jump " + head);
        emit("label " + end);
        return false;
    }
    if (keyword == "break" || keyword == "continue") {
        if (loops.empty()) fail(start, "'" + keyword + "' outside a loop");
        emit("jump " + (keyword == "break" ? loops.back().second : loops.back().first));
    } else if (ctx->lVal()) {
        auto target = address(ctx->lVal());
        if (target.constant) fail(start, "assignment to a constant");
        if (!target.type.dims.empty()) fail(start, "cannot assign a whole array");
        if (target.arrayParam) writes[*target.arrayParam].written = true;
        expect(target.type, expression(ctx->exp()), ctx->exp()->getStart());
        emit("store");
    } else if (ctx->exp() && !expression(ctx->exp()).scalar("void")) {
        emit("drop");
    }
    return false;
}

Symbol Frontend::address(P::LValContext* ctx) {
    const auto name = ctx->Ident()->getText();
    for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) {
        auto it = scope->find(name);
        if (it == scope->end()) continue;
        auto symbol = it->second;
        emit("addr " + symbol.slot);
        for (auto index : ctx->exp()) {
            if (symbol.type.dims.empty()) fail(index->getStart(), "too many indices for '" + name + "'");
            expect({"int"}, expression(index), index->getStart());
            symbol.type.dims.erase(symbol.type.dims.begin());
            emit("index");
        }
        return symbol;
    }
    fail(ctx->getStart(), "undeclared variable '" + name + "'");
}

Type Frontend::call(P::FuncCallContext* ctx) {
    const auto name = ctx->Ident()->getText();
    auto it = functions.find(name);
    if (it == functions.end()) fail(ctx->getStart(), "undeclared function '" + name + "'");
    const auto& signature = it->second;
    const auto args = ctx->funcRParams() ? ctx->funcRParams()->exp() : std::vector<P::ExpContext*>{};
    if (args.size() != signature.params.size()) fail(ctx->getStart(), "wrong argument count for '" + name + "'");
    for (size_t i = 0; i < args.size(); ++i) {
        const auto& param = signature.params[i];
        Symbol origin{};
        expect(param.type, expression(args[i], &origin), args[i]->getStart());
        if (param.arrayParam) {
            if (origin.constant) constArguments.emplace_back(*param.arrayParam, args[i]->getStart());
            if (origin.arrayParam) writes[*param.arrayParam].callers.push_back(*origin.arrayParam);
        }
    }
    emit("call " + name);
    return signature.result;
}

Type Frontend::push(const Literal& value) {
    emit("push " + value.type.name() + " " + value.value);
    return value.type;
}

Type Frontend::expression(Rule* ctx, Symbol* origin) {
    switch (ctx->getRuleIndex()) {
    case P::RuleNumber:
        return push(literal(ctx->getStart()));
    case P::RuleLVal: {
        auto value = address(static_cast<P::LValContext*>(ctx));
        if (value.type.dims.empty()) emit("load");
        else if (origin) *origin = value;
        return value.type;
    }
    case P::RuleFuncCall:
        return call(static_cast<P::FuncCallContext*>(ctx));
    }
    // Both expression hierarchies have the same four shapes above their leaves:
    // a single precedence child, parentheses, a prefix operator, or an infix operator.
    const auto& nodes = ctx->children;
    if (nodes.size() == 1) return expression(static_cast<Rule*>(nodes[0]), origin);
    if (dynamic_cast<Node*>(nodes[0])) {
        const auto op = nodes[0]->getText();
        auto child = static_cast<Rule*>(nodes[1]);
        if (op == "(") return expression(child, origin);
        // The magnitude of -2147483648 alone does not fit into a signed int.
        if (op == "-" && child->getStart() == child->getStop() &&
            child->getStart()->getType() == P::IntConst) {
            return push(literal(child->getStart(), op));
        }
        auto type = expression(child);
        if (op == "!") expect({"bool"}, type, ctx->getStart());
        else if (!type.numeric()) fail(ctx->getStart(), "unary '" + op + "' requires a numeric scalar");
        if (op != "+") emit("unary " + op);
        return type;
    }
    return binary(ctx, static_cast<Rule*>(nodes[0]), nodes[1]->getText(), static_cast<Rule*>(nodes[2]));
}

Type Frontend::binary(Rule* ctx, Rule* left, const std::string& op, Rule* right) {
    auto lhs = expression(left);
    if (op == "&&" || op == "||") {
        expect({"bool"}, lhs, left->getStart());
        const auto skip = label(), end = label();
        emit((op == "&&" ? "brfalse " : "brtrue ") + skip);
        expect({"bool"}, expression(right), right->getStart());
        emit("jump " + end);
        emit("label " + skip);
        push({{"bool"}, op == "&&" ? "false" : "true"});
        emit("label " + end);
        return {"bool"};
    }
    if (!lhs.numeric()) fail(ctx->getStart(), "operator '" + op + "' requires numeric scalar operands");
    expect(lhs, expression(right), right->getStart());
    if (op == "%" && !(lhs.scalar("int") || lhs.scalar("char"))) {
        fail(ctx->getStart(), "remainder requires integer operands");
    }
    emit("binary " + op);
    if (op == "==" || op == "!=" || op == "<" || op == ">" || op == "<=" || op == ">=") return {"bool"};
    return lhs;
}

} // namespace

std::string compileProgram(P::CompUnitContext* tree) {
    return Frontend().compile(tree);
}
