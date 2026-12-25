#include "ir.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace ir {
namespace {

using Code = std::vector<Instruction>;

Instruction boolean(bool value) {
    return {Op::Push, value ? "true" : "false", {"bool"}};
}

// A product of two int32 operands fits in int64. Leave overflow and division
// by zero to the target rather than evaluating an invalid operation in the host.
std::optional<Instruction> fold(int64_t x, const std::string& op, int64_t y) {
    if (op == "<") return boolean(x < y);
    if (op == ">") return boolean(x > y);
    if (op == "<=") return boolean(x <= y);
    if (op == ">=") return boolean(x >= y);
    if (op == "==") return boolean(x == y);
    if (op == "!=") return boolean(x != y);

    int64_t result;
    if (op == "+") result = x + y;
    else if (op == "-") result = x - y;
    else if (op == "*") result = x * y;
    else if (op == "/" && y != 0) result = x / y;
    else if (op == "%" && y != 0) result = x % y;
    else return {};
    if (result < INT32_MIN || result > INT32_MAX) return {};
    return Instruction{Op::Push, std::to_string(result), {"int"}};
}

void simplify(Code& code, const Instruction& inst) {
    if (code.empty() || code.back().op != Op::Push) {
        code.push_back(inst);
        return;
    }
    auto& right = code.back();
    if (inst.op == Op::Drop) {
        code.pop_back();
        return;
    }
    if (inst.op == Op::BrTrue || inst.op == Op::BrFalse) {
        if ((right.arg == "true") == (inst.op == Op::BrTrue)) right = {Op::Jump, inst.arg};
        else code.pop_back();
        return;
    }
    if (inst.op == Op::Unary && inst.arg == "!") {
        right = boolean(right.arg == "false");
        return;
    }
    if (inst.op == Op::Unary && inst.type.scalar("int")) {
        if (auto value = fold(0, "-", std::stoll(right.arg))) {
            right = *value;
            return;
        }
    }
    if (inst.op == Op::Binary && inst.type.scalar("int")) {
        const auto y = std::stoll(right.arg);
        if (code.size() >= 2 && code[code.size() - 2].op == Op::Push) {
            auto& left = code[code.size() - 2];
            if (auto value = fold(std::stoll(left.arg), inst.arg, y)) {
                left = *value;
                code.pop_back();
                return;
            }
        }
        // Keep the entire left operand, including any calls which produced it.
        if ((y == 0 && (inst.arg == "+" || inst.arg == "-")) ||
            (y == 1 && (inst.arg == "*" || inst.arg == "/"))) {
            code.pop_back();
            return;
        }
    }
    code.push_back(inst);
}

bool transfer(Op op) {
    return op == Op::Jump || op == Op::BrTrue || op == Op::BrFalse;
}

struct Block {
    size_t begin, end;
    std::vector<size_t> successors{};
    bool reachable = false;
};

Code simplifyFlow(const Code& code) {
    std::vector<Block> blocks;
    std::unordered_map<std::string, size_t> labels;
    for (size_t start = 0; start < code.size();) {
        if (code[start].op == Op::Label) labels.emplace(code[start].arg, blocks.size());
        size_t end = start + 1;
        while (end < code.size() && code[end].op != Op::Label &&
               !transfer(code[end - 1].op) && code[end - 1].op != Op::Ret) ++end;
        blocks.push_back({start, end});
        start = end;
    }
    for (size_t i = 0; i < blocks.size(); ++i) {
        auto& block = blocks[i];
        const auto& last = code[block.end - 1];
        if (transfer(last.op)) block.successors.push_back(labels.at(last.arg));
        if (last.op != Op::Ret && last.op != Op::Jump && i + 1 < blocks.size()) {
            block.successors.push_back(i + 1);
        }
    }
    std::vector<size_t> pending{0};
    while (!pending.empty()) {
        auto& block = blocks.at(pending.back());
        pending.pop_back();
        if (block.reachable) continue;
        block.reachable = true;
        pending.insert(pending.end(), block.successors.begin(), block.successors.end());
    }

    Code result;
    for (const auto& block : blocks) {
        if (!block.reachable) continue;
        if (!result.empty() && result.back().op == Op::Jump &&
            code[block.begin].op == Op::Label && result.back().arg == code[block.begin].arg) {
            result.pop_back();
        }
        result.insert(result.end(), code.begin() + block.begin, code.begin() + block.end);
    }
    std::unordered_set<std::string> targets;
    for (const auto& inst : result) {
        if (transfer(inst.op)) targets.insert(inst.arg);
    }
    result.erase(std::remove_if(result.begin(), result.end(), [&](const Instruction& inst) {
        return inst.op == Op::Label && !targets.count(inst.arg);
    }), result.end());
    return result;
}

} // namespace

void optimize(Function& function) {
    // Removing a branch can expose another constant condition at a join.
    size_t previous;
    do {
        previous = function.code.size();
        Code code;
        for (const auto& inst : function.code) simplify(code, inst);
        function.code = simplifyFlow(code);
    } while (function.code.size() < previous);
}

} // namespace ir
