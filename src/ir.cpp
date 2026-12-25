#include "ir.h"

#include <sstream>

namespace ir {

std::string Type::name() const {
    std::string result = base;
    for (auto d : dims) result += "[" + (d ? std::to_string(d) : "") + "]";
    return result;
}

bool Type::accepts(const Type& actual) const {
    if (base != actual.base || dims.size() != actual.dims.size()) return false;
    for (size_t i = 0; i < dims.size(); ++i) {
        if (dims[i] != 0 && dims[i] != actual.dims[i]) return false;
    }
    return true;
}

static void writeObject(std::ostream& out, const Object& object) {
    out << object.slot << ' ' << object.type.name() << (object.constant ? " const" : " var");
    for (const auto& [offset, value] : object.values) out << ' ' << offset << '=' << value;
}

std::string Program::text() const {
    static const std::map<Op, std::string> names = {
        {Op::Local, "local"}, {Op::Addr, "addr"}, {Op::Index, "index"}, {Op::Load, "load"},
        {Op::Store, "store"}, {Op::Push, "push"}, {Op::Drop, "drop"}, {Op::Unary, "unary"},
        {Op::Binary, "binary"}, {Op::Call, "call"}, {Op::Label, "label"}, {Op::Jump, "jump"},
        {Op::BrTrue, "brtrue"}, {Op::BrFalse, "brfalse"}, {Op::Ret, "ret"}
    };
    std::ostringstream out;
    out << "cact-ir 1\n";
    for (const auto& global : globals) {
        out << "global ";
        writeObject(out, global);
        out << '\n';
    }
    for (const auto& f : functions) {
        out << "func " << f.name << ' ' << f.result;
        for (const auto& p : f.params) out << ' ' << p.slot << ' ' << p.type.name();
        out << '\n';
        for (const auto& inst : f.code) {
            out << "  " << names.at(inst.op);
            if (inst.op == Op::Local) {
                out << ' ';
                writeObject(out, f.locals.at(inst.arg));
            } else {
                if (inst.op == Op::Push) out << ' ' << inst.type.base;
                if (!inst.arg.empty()) out << ' ' << inst.arg;
            }
            out << '\n';
        }
        out << "end\n";
    }
    return out.str();
}

} // namespace ir
