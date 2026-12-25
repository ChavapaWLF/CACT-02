#include "rv64.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <unordered_set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

namespace {

using ir::Function;
using ir::Instruction;
using ir::Object;
using ir::Op;
using std::string;
using std::to_string;

bool floating(const string& type) {
    return type == "float" || type == "double";
}

string suffix(const string& type) {
    return type == "float" ? ".s" : ".d";
}

int width(const string& type) {
    if (type == "char" || type == "bool") return 1;
    if (type == "double" || type == "ptr") return 8;
    return 4;
}

int64_t sizeOf(const ir::Type& type) {
    int64_t size = width(type.base);
    for (size_t extent : type.dims) {
        if (extent == 0 || extent > size_t(INT64_MAX / size)) {
            throw std::overflow_error("invalid RV64 object size");
        }
        size *= extent;
    }
    return size;
}

// Preserve the bit pattern of floating literals, including negative zero.
int64_t bits(const string& type, const string& literal) {
    if (type == "bool") return literal == "true";
    if (type == "float") {
        const auto value = std::strtof(literal.c_str(), nullptr);
        int32_t raw;
        std::memcpy(&raw, &value, sizeof(raw));
        return raw;
    }
    if (type == "double") {
        const auto value = std::strtod(literal.c_str(), nullptr);
        int64_t raw;
        std::memcpy(&raw, &value, sizeof(raw));
        return raw;
    }
    return std::stoll(literal);
}

string globalName(const string& slot) {
    // CACT permits a variable and a function to share the same identifier.
    return ".Lobj." + slot.substr(1);
}

// Keep the I/O implementation and startup symbols visible to libc even when
// a source function uses the same name. Other functions retain their C ABI.
string functionName(const string& name) {
    static const std::unordered_set<string> runtime = {
        "getchar", "putchar", "printf", "scanf", "puts", "exit", "abort", "atexit",
        "malloc", "free", "memcpy", "memset", "strlen", "read", "write"
    };
    if (name.front() == '_' || runtime.count(name)) return "cact." + name;
    return name;
}

void emitGlobal(std::ostream& out, const Object& object) {
    const auto& type = object.type.base;
    const auto name = globalName(object.slot);
    const auto size = sizeOf(object.type);
    const auto unit = width(type);
    std::ostringstream data;
    int64_t cursor = 0;
    for (const auto& [index, literal] : object.values) {
        const auto value = bits(type, literal);
        if (value == 0) continue;
        const int64_t offset = index * unit;
        if (offset > cursor) data << "\t.zero " << offset - cursor << '\n';
        data << (unit == 8 ? "\t.dword " : unit == 4 ? "\t.word " : "\t.byte ") << value << '\n';
        cursor = offset + unit;
    }
    out << (object.constant ? ".section .rodata" : cursor ? ".data" : ".bss")
        << "\n.balign " << unit << "\n.type " << name << ", @object\n.size " << name
        << ", " << size << '\n' << name << ":\n" << data.str();
    if (cursor < size) out << "\t.zero " << size - cursor << '\n';
}

string loadOp(const string& type) {
    if (type == "double") return "fld";
    if (type == "float") return "flw";
    if (type == "ptr") return "ld";
    if (type == "char") return "lb";
    if (type == "bool") return "lbu";
    return "lw";
}

string storeOp(const string& type) {
    if (type == "double") return "fsd";
    if (type == "float") return "fsw";
    if (type == "ptr") return "sd";
    return width(type) == 1 ? "sb" : "sw";
}

string paramType(const Object& param) {
    return param.type.dims.empty() ? param.type.base : "ptr";
}

// Named LP64D arguments have independent integer and FP register sequences.
// Once fa0-fa7 are full the integer convention also carries floating values.
struct Arguments {
    int integers = 0, floats = 0;
    int64_t bytes = 0;

    string next(const string& type) {
        if (floating(type) && floats < 8) return "fa" + to_string(floats++);
        if (integers < 8) return "a" + to_string(integers++);
        bytes += 8;
        return {};
    }
};

struct Location {
    string reg;
    int64_t offset = 0;
    bool indirect = false; // A parameter holding the caller's array address.
};

using Locations = std::map<string, Location>;

// Linear scan over local lifetimes. A value used in a loop and defined before
// the header must survive the back edge, even after its last textual use.
void allocateRegisters(const Function& f, Locations& locations) {
    struct Interval {
        string slot;
        size_t start, end;
        bool fp;
    };
    std::vector<Interval> intervals;
    std::unordered_map<string, size_t> indices, labels;
    auto define = [&](const Object& object, size_t pos) {
        indices[object.slot] = intervals.size();
        intervals.push_back({object.slot, pos, pos, floating(paramType(object))});
    };
    for (const auto& param : f.params) define(param, 0);
    for (size_t i = 0; i < f.code.size(); ++i) {
        const auto& inst = f.code[i];
        if (inst.op == Op::Local) {
            const auto& object = f.locals.at(inst.arg);
            if (object.type.dims.empty()) define(object, i + 1);
        } else if (inst.op == Op::Addr && indices.count(inst.arg)) {
            intervals[indices.at(inst.arg)].end = i + 1;
        } else if (inst.op == Op::Label) {
            labels[inst.arg] = i + 1;
        } else if ((inst.op == Op::Jump || inst.op == Op::BrTrue || inst.op == Op::BrFalse)
                   && labels.count(inst.arg)) {
            const auto header = labels.at(inst.arg);
            for (auto& live : intervals) {
                if (live.start < header && live.end >= header) live.end = i + 1;
            }
        }
    }
    std::vector<size_t> integerFree(11), floatFree(12);
    for (const auto& live : intervals) {
        auto& available = live.fp ? floatFree : integerFree;
        auto it = std::find_if(available.begin(), available.end(),
                               [&](size_t first) { return first <= live.start; });
        if (it == available.end()) continue; // Spill this interval to its frame slot.
        const auto index = it - available.begin();
        locations[live.slot].reg = live.fp ? "fs" + to_string(index) : "s" + to_string(index + 1);
        *it = live.end + 1;
    }
}

bool immediate(int64_t n) {
    return -2048 <= n && n <= 2047;
}

int shiftAmount(int64_t n) {
    if (n <= 0 || (n & (n - 1))) return -1;
    int shift = 0;
    while (n > 1) {
        ++shift;
        n >>= 1;
    }
    return shift;
}

enum class Source { Object, Literal, Register, Stack };

struct Value {
    string type;
    Source source;
    string name;
    int64_t offset = 0;
};

class Generator {
public:
    Generator(const Function& f, int level) : function(f), optimize(level > 0) {
        if (level >= 2) allocateRegisters(f, locations);
        for (const auto& param : f.params) {
            auto& loc = locations[param.slot];
            loc.indirect = !param.type.dims.empty();
            if (loc.reg.empty()) loc.offset = reserve(8);
        }
        for (const auto& inst : f.code) {
            if (inst.op != Op::Local) continue;
            auto& loc = locations[inst.arg];
            if (loc.reg.empty()) loc.offset = reserve(sizeOf(f.locals.at(inst.arg).type));
        }
        for (const auto& [slot, loc] : locations) {
            if (!loc.reg.empty() && !saved.count(loc.reg)) saved[loc.reg] = reserve(8);
        }
    }
    void generate(std::ostream& out);

private:
    const Function& function;
    bool optimize;
    Locations locations;
    std::map<string, int64_t> saved;
    int64_t frame = 16, spills = 0, outgoing = 0;
    std::ostringstream body;
    std::vector<Value> stack;
    std::map<string, std::vector<Value>> incoming;
    size_t nextLoop = 0;

    int64_t reserve(int64_t bytes) {
        if (bytes > INT64_MAX - 7 - frame) throw std::overflow_error("stack frame too large");
        frame += (bytes + 7) & ~int64_t(7);
        return -frame;
    }

    string label(const string& name) const { return ".Lfn." + function.name + "." + name; }
    void emit(const string& line) { body << '\t' << line << '\n'; }
    void addOffset(const string& dst, const string& base, int64_t offset);
    void memory(const string& op, const string& reg, const string& base, int64_t offset);
    void move(const string& type, const string& dst, const string& src);
    void literal(const string& type, const string& dst, int64_t value);
    void initialize(const Object& object);
    void read(const Value& value, const string& dst);
    void write(const Location& loc, const string& type, const string& src);
    void access(const Value& addr, const string& type, const string& reg, bool store);
    void spill(size_t depth);
    void flush(size_t count);
    string temporary(const string& type) const;
    void push(const string& type, const string& reg);
    void produce(const string& type, const string& op, const string& operands);
    Value pop();
    string operand(const Value& value, int index);
    void parameters();
    void call(const Instruction& inst);
    void binary(const Instruction& inst);
    void translate(const Instruction& inst);
};

void Generator::addOffset(const string& dst, const string& base, int64_t offset) {
    if (immediate(offset)) emit("addi " + dst + ", " + base + ", " + to_string(offset));
    else {
        emit("li t6, " + to_string(offset));
        emit("add " + dst + ", " + base + ", t6");
    }
}

void Generator::memory(const string& op, const string& reg, const string& base, int64_t offset) {
    if (immediate(offset)) emit(op + " " + reg + ", " + to_string(offset) + "(" + base + ")");
    else {
        addOffset("t6", base, offset);
        emit(op + " " + reg + ", 0(t6)");
    }
}

void Generator::move(const string& type, const string& dst, const string& src) {
    if (dst == src) return;
    const string op = floating(type) ? "fmv" + suffix(type) : "mv";
    emit(op + " " + dst + ", " + src);
}

void Generator::literal(const string& type, const string& dst, int64_t value) {
    if (!floating(type)) {
        emit("li " + dst + ", " + to_string(value));
        return;
    }
    emit("li t5, " + to_string(value));
    emit(string(type == "float" ? "fmv.w.x " : "fmv.d.x ") + dst + ", t5");
}

void Generator::write(const Location& loc, const string& type, const string& src) {
    if (!loc.reg.empty()) move(type, loc.reg, src);
    else memory(storeOp(type), src, "s0", loc.offset);
}

void Generator::initialize(const Object& object) {
    const auto& loc = locations.at(object.slot);
    const auto& type = object.type.base;
    if (object.type.dims.empty()) {
        const auto value = object.values.empty() ? 0 : bits(type, object.values.front().second);
        if (!loc.reg.empty()) literal(type, loc.reg, value);
        else {
            const string reg = floating(type) ? "ft0" : "t0";
            literal(type, reg, value);
            write(loc, type, reg);
        }
        return;
    }

    // Each local owns a whole number of aligned 8-byte slots. Clear them
    // every time execution reaches the declaration, including loop re-entry.
    const auto words = (sizeOf(object.type) + 7) / 8;
    if (words <= 4) {
        for (int64_t i = 0; i < words; ++i) memory("sd", "zero", "s0", loc.offset + i * 8);
    } else {
        const auto loop = label("zero" + to_string(nextLoop++));
        addOffset("t0", "s0", loc.offset);
        emit("li t1, " + to_string(words));
        body << loop << ":\n";
        emit("sd zero, 0(t0)");
        emit("addi t0, t0, 8");
        emit("addi t1, t1, -1");
        emit("bnez t1, " + loop);
    }
    for (const auto& [index, text] : object.values) {
        const auto value = bits(type, text);
        if (value == 0) continue;
        const string reg = floating(type) ? "ft0" : "t0";
        literal(type, reg, value);
        memory(storeOp(type), reg, "s0", loc.offset + index * width(type));
    }
}

void Generator::read(const Value& value, const string& dst) {
    switch (value.source) {
    case Source::Literal:
        literal(value.type, dst, bits(value.type, value.name));
        break;
    case Source::Register:
        move(value.type, dst, value.name);
        break;
    case Source::Stack:
        memory(loadOp(value.type), dst, "s0", value.offset);
        break;
    case Source::Object:
        if (value.name.front() == '@') {
            emit("lla " + dst + ", " + globalName(value.name));
        } else {
            const auto& loc = locations.at(value.name);
            if (!loc.indirect) addOffset(dst, "s0", loc.offset);
            else if (!loc.reg.empty()) move("ptr", dst, loc.reg);
            else memory("ld", dst, "s0", loc.offset);
        }
        break;
    }
}

void Generator::access(const Value& addr, const string& type, const string& reg, bool store) {
    if (addr.source == Source::Object && addr.name.front() == '%') {
        const auto& loc = locations.at(addr.name);
        if (store) write(loc, type, reg);
        else if (!loc.reg.empty()) move(type, reg, loc.reg);
        else memory(loadOp(type), reg, "s0", loc.offset);
        return;
    }
    const auto base = operand(addr, 1);
    memory(store ? storeOp(type) : loadOp(type), reg, base, 0);
}

string Generator::operand(const Value& value, int index) {
    if (value.source == Source::Register) return value.name;
    const string reg = (floating(value.type) ? "ft" : "t") + to_string(index);
    read(value, reg);
    return reg;
}

void Generator::spill(size_t depth) {
    auto& value = stack[depth];
    if (value.source == Source::Stack) return;
    const auto bytes = int64_t(depth + 1) * 8;
    if (frame > INT64_MAX - bytes) throw std::overflow_error("expression stack too large");
    spills = std::max(spills, bytes);
    const auto reg = operand(value, 0);
    memory(storeOp(value.type), reg, "s0", -frame - bytes);
    value = {value.type, Source::Stack, {}, -frame - bytes};
}

void Generator::flush(size_t count) {
    for (size_t i = 0; i < count; ++i) spill(i);
}

string Generator::temporary(const string& type) const {
    const auto depth = stack.size();
    const auto index = optimize && depth < 3 ? depth + 2 : 0;
    return (floating(type) ? "ft" : "t") + to_string(index);
}

void Generator::produce(const string& type, const string& op, const string& operands) {
    const auto dst = temporary(type);
    emit(op + " " + dst + ", " + operands);
    if (type == "char") {
        emit("slli " + dst + ", " + dst + ", 56");
        emit("srai " + dst + ", " + dst + ", 56");
    }
    push(type, dst);
}

void Generator::push(const string& type, const string& reg) {
    const auto depth = stack.size();
    if (optimize && depth < 3) {
        const auto temp = temporary(type);
        move(type, temp, reg);
        stack.push_back({type, Source::Register, temp});
    } else {
        stack.push_back({type, Source::Register, reg});
        spill(depth);
    }
}

Value Generator::pop() {
    auto value = std::move(stack.back());
    stack.pop_back();
    return value;
}

void Generator::parameters() {
    Arguments args;
    for (const auto& param : function.params) {
        const auto type = paramType(param);
        auto reg = args.next(type);
        if (reg.empty()) {
            reg = floating(type) ? "ft0" : "t0";
            memory(loadOp(type), reg, "s0", args.bytes - 8);
        } else if (floating(type) && reg.front() == 'a') {
            emit(string(type == "float" ? "fmv.w.x ft0, " : "fmv.d.x ft0, ") + reg);
            reg = "ft0";
        }
        write(locations.at(param.slot), type, reg);
    }
}

void Generator::call(const Instruction& inst) {
    const size_t first = stack.size() - inst.arity;
    // Outer expression values must survive nested calls. Symbolic addresses
    // and literals can be reconstructed without saving caller-saved registers.
    for (size_t i = 0; i < first; ++i) {
        if (stack[i].source == Source::Register) spill(i);
    }
    Arguments args;
    for (size_t i = first; i < stack.size(); ++i) {
        const auto& value = stack[i];
        const auto reg = args.next(value.type);
        if (reg.empty()) {
            const auto src = operand(value, 0);
            memory(floating(value.type) ? storeOp(value.type) : "sd", src, "sp", args.bytes - 8);
        } else if (floating(value.type) && reg.front() == 'a') {
            const auto src = operand(value, 0);
            emit(string(value.type == "float" ? "fmv.x.w " : "fmv.x.d ") + reg + ", " + src);
        } else {
            read(value, reg);
        }
    }
    outgoing = std::max(outgoing, args.bytes);
    stack.resize(first);
    // The course archive only supplies numeric and boolean I/O.
    if (inst.arg == "print_char") emit("call putchar");
    else if (inst.arg == "get_char") {
        emit("call getchar");
        emit("slli a0, a0, 56");
        emit("srai a0, a0, 56");
    } else emit("call " + functionName(inst.arg));
    const auto& result = inst.type.base;
    if (result != "void") push(result, floating(result) ? "fa0" : "a0");
}

void Generator::binary(const Instruction& inst) {
    auto right = pop();
    auto left = pop();
    const auto& op = inst.arg;
    const auto& type = inst.type.base;
    if (optimize && type == "int") {
        if ((op == "+" || op == "*") && left.source == Source::Literal) std::swap(left, right);
        if (right.source == Source::Literal) {
            const auto factor = std::stoll(right.name);
            const auto delta = op == "-" ? -factor : factor;
            if ((op == "+" || op == "-") && immediate(delta)) {
                const auto reg = operand(left, 0);
                produce(type, "addiw", reg + ", " + to_string(delta));
                return;
            }
            if (op == "*" && shiftAmount(factor) >= 0) {
                const auto reg = operand(left, 0);
                produce(type, "slliw", reg + ", " + to_string(shiftAmount(factor)));
                return;
            }
        }
    }

    auto x = operand(left, 0);
    auto y = operand(right, 1);
    if (floating(type)) {
        static const std::map<string, string> arithmetic = {
            {"+", "fadd"}, {"-", "fsub"}, {"*", "fmul"}, {"/", "fdiv"}
        };
        if (arithmetic.count(op)) {
            produce(type, arithmetic.at(op) + suffix(type), x + ", " + y);
            return;
        }
        if (op == ">" || op == ">=") std::swap(x, y);
        const string cmp = (op == "==" || op == "!=") ? "feq" :
                           (op == "<" || op == ">") ? "flt" : "fle";
        if (op == "!=") {
            emit("feq" + suffix(type) + " t0, " + x + ", " + y);
            produce("bool", "seqz", "t0");
        } else produce("bool", cmp + suffix(type), x + ", " + y);
        return;
    }
    static const std::map<string, string> arithmetic = {
        {"+", "addw"}, {"-", "subw"}, {"*", "mulw"}, {"/", "divw"}, {"%", "remw"}
    };
    if (arithmetic.count(op)) {
        produce(type, arithmetic.at(op), x + ", " + y);
    } else if (op == "==" || op == "!=") {
        emit("xor t0, " + x + ", " + y);
        produce("bool", op == "==" ? "seqz" : "snez", "t0");
    } else {
        if (op == ">" || op == "<=") std::swap(x, y);
        if (op == ">=" || op == "<=") {
            emit("slt t0, " + x + ", " + y);
            produce("bool", "xori", "t0, 1");
        } else produce("bool", "slt", x + ", " + y);
    }
}

void Generator::translate(const Instruction& inst) {
    const auto& type = inst.type.base;
    switch (inst.op) {
    case Op::Local:
        initialize(function.locals.at(inst.arg));
        break;
    case Op::Push:
        stack.push_back({type, Source::Literal, inst.arg});
        if (!optimize) spill(stack.size() - 1);
        break;
    case Op::Addr:
        stack.push_back({"ptr", Source::Object, inst.arg});
        break;
    case Op::Index: {
        const auto index = pop();
        const auto address = pop();
        const auto base = operand(address, 0);
        const auto offset = operand(index, 1);
        const auto stride = sizeOf(inst.type);
        const int shift = shiftAmount(stride);
        if (shift >= 0) emit("slli t1, " + offset + ", " + to_string(shift));
        else {
            emit("li t5, " + to_string(stride));
            emit("mul t1, " + offset + ", t5");
        }
        produce("ptr", "add", base + ", t1");
        break;
    }
    case Op::Load: {
        const auto addr = pop();
        // A scalar local cannot be aliased by a callee. Its register stays
        // valid until the enclosing expression has been consumed.
        if (addr.source == Source::Object && addr.name.front() == '%') {
            const auto& loc = locations.at(addr.name);
            if (!loc.reg.empty()) {
                stack.push_back({type, Source::Register, loc.reg});
                break;
            }
        }
        const auto dst = temporary(type);
        access(addr, type, dst, false);
        push(type, dst);
        break;
    }
    case Op::Store: {
        const auto src = operand(pop(), 0);
        access(pop(), type, src, true);
        break;
    }
    case Op::Drop:
        pop();
        break;
    case Op::Unary: {
        const auto src = operand(pop(), 0);
        if (inst.arg == "!") produce(type, "seqz", src);
        else if (floating(type)) produce(type, "fneg" + suffix(type), src);
        else produce(type, "negw", src);
        break;
    }
    case Op::Binary:
        binary(inst);
        break;
    case Op::Call:
        call(inst);
        break;
    case Op::Label:
        // Short-circuit paths can reach a join with a boolean on the IR
        // stack. Both predecessors store it in the same depth-indexed slot.
        flush(stack.size());
        if (incoming.count(inst.arg)) stack = incoming.at(inst.arg);
        body << label(inst.arg) << ":\n";
        break;
    case Op::Jump:
        flush(stack.size());
        incoming[inst.arg] = stack;
        stack.clear();
        emit("j " + label(inst.arg));
        break;
    case Op::BrTrue:
    case Op::BrFalse: {
        const auto condition = pop();
        flush(stack.size());
        incoming[inst.arg] = stack;
        const auto src = operand(condition, 0);
        emit(string(inst.op == Op::BrTrue ? "bnez " : "beqz ") + src + ", " + label(inst.arg));
        break;
    }
    case Op::Ret:
        if (function.result != "void") read(pop(), floating(function.result) ? "fa0" : "a0");
        emit("j " + label("return"));
        break;
    }
}

void Generator::generate(std::ostream& out) {
    parameters();
    for (const auto& inst : function.code) translate(inst);
    // Frame addresses above were relative to the entry sp. Only the maximum
    // operand depth and outgoing argument area depend on the generated body.
    if (frame > INT64_MAX - spills - outgoing - 15) throw std::overflow_error("stack frame too large");
    const auto size = (frame + spills + outgoing + 15) & ~int64_t(15);
    const auto name = functionName(function.name);
    out << "\n.balign 2\n.globl " << name << "\n.type " << name << ", @function\n" << name << ":\n";
    out << "\tmv t5, sp\n";
    if (immediate(-size)) out << "\taddi sp, sp, " << -size << '\n';
    else out << "\tli t6, " << size << "\n\tsub sp, sp, t6\n";
    out << "\tsd ra, -8(t5)\n\tsd s0, -16(t5)\n\tmv s0, t5\n";
    const auto instructions = body.str();
    body.str({});
    for (const auto& [reg, offset] : saved) {
        memory(reg.front() == 'f' ? "fsd" : "sd", reg, "s0", offset);
    }
    out << body.str() << instructions << label("return") << ":\n";
    body.str({});
    for (const auto& [reg, offset] : saved) {
        memory(reg.front() == 'f' ? "fld" : "ld", reg, "s0", offset);
    }
    out << body.str() << "\tld ra, -8(s0)\n\tld t5, -16(s0)\n\tmv sp, s0\n\tmv s0, t5\n\tret\n"
        << ".size " << name << ", .-" << name << '\n';
}

} // namespace

std::string emitAssembly(const ir::Program& program, int optimization) {
    std::ostringstream out;
    out << ".option nopic\n.attribute stack_align, 16\n";
    for (const auto& global : program.globals) emitGlobal(out, global);
    out << ".text\n";
    for (const auto& function : program.functions) Generator(function, optimization).generate(out);
    out << ".section .note.GNU-stack,\"\",@progbits\n";
    return out.str();
}
