#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace ir {

struct Type {
    std::string base;
    std::vector<size_t> dims{}; // An omitted outer parameter extent is zero.

    bool scalar(const std::string& name) const { return dims.empty() && base == name; }
    bool numeric() const { return dims.empty() && base != "bool" && base != "void"; }
    std::string name() const;
    bool accepts(const Type& actual) const;
};

using Initializer = std::vector<std::pair<size_t, std::string>>;

struct Object {
    std::string slot;
    Type type;
    bool constant = false;
    Initializer values{};
};

enum class Op {
    Local, Addr, Index, Load, Store, Push, Drop, Unary, Binary, Call,
    Label, Jump, BrTrue, BrFalse, Ret
};

struct Instruction {
    Op op;
    std::string arg{};
    // For push, call and arithmetic: literal, result or operand type.
    // For index: the subarray remaining after removing one dimension.
    Type type{};
    size_t arity = 0;
};

struct Function {
    std::string name, result;
    std::vector<Object> params{};
    std::map<std::string, Object> locals{};
    std::vector<Instruction> code{};
};

struct Program {
    std::vector<Object> globals;
    std::vector<Function> functions;

    std::string text() const;
};

void optimize(Function& function);

} // namespace ir
