#!/usr/bin/env python3
"""Read and execute CACT stack IR."""

from dataclasses import dataclass, field
import math
import operator
import re
import struct
import sys


TYPES = {"bool", "char", "int", "float", "double"}
BUILTINS = {"print_" + base for base in TYPES} | {"get_int", "get_float", "get_double", "get_char"}
NAME = re.compile(r"[A-Za-z_][A-Za-z_0-9]*")
LOCAL = re.compile(r"%[A-Za-z_0-9]+")
INT = re.compile(rb"[+-]?[0-9]+")
REAL = re.compile(rb"[+-]?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][+-]?[0-9]+)?")
BOUNDS = {"int": (-(2**31), 2**31 - 1), "char": (-128, 127)}
ZERO = {"bool": False, "char": 0, "int": 0, "float": 0.0, "double": 0.0}
ARITHMETIC = {"+": operator.add, "-": operator.sub, "*": operator.mul}
COMPARE = {"==": operator.eq, "!=": operator.ne, "<": operator.lt, ">": operator.gt,
           "<=": operator.le, ">=": operator.ge}
BRANCHES = {"jump", "brtrue", "brfalse"}


class Fault(ValueError):
    pass


def require(condition, message):
    if not condition:
        raise Fault(message)


@dataclass(frozen=True)
class Type:
    base: str
    dims: tuple = ()

    def accepts(self, other):
        return (self.base == other.base and len(self.dims) == len(other.dims)
                and all(d == 0 or d == a for d, a in zip(self.dims, other.dims)))


def parse_type(text, parameter=False):
    match = re.fullmatch(r"(bool|char|int|double|float)((?:\[[0-9]*\])*)", text)
    require(match, f"invalid data type {text!r}")
    dims = []
    for size in re.findall(r"\[([0-9]*)\]", match[2]):
        if size:
            extent = int(size)
            require(0 < extent <= BOUNDS["int"][1], "array extent out of range")
        else:
            require(parameter and not dims, "only a parameter's outer extent may be omitted")
            extent = 0
        dims.append(extent)
    return Type(match[1], tuple(dims))


def checked(base, value):
    if base in BOUNDS:
        low, high = BOUNDS[base]
        require(low <= value <= high, f"{base} overflow")
    elif base in ("float", "double"):
        if base == "float":
            try:
                value, = struct.unpack("=f", struct.pack("=f", value))
            except OverflowError:
                raise Fault("float overflow") from None
        require(math.isfinite(value), f"{base} overflow")
    return value


@dataclass(frozen=True)
class Scalar:
    base: str
    value: object


def literal(base, text):
    if base == "bool":
        require(text in ("true", "false"), "invalid bool literal")
        return Scalar(base, text == "true")
    require(base in TYPES, f"unknown scalar type {base!r}")
    data = text.encode()
    if base in BOUNDS:
        require(INT.fullmatch(data), "invalid integer literal")
        value = int(data)
    else:
        require(REAL.fullmatch(data), "invalid floating literal")
        value = float(data)
    return Scalar(base, checked(base, value))


@dataclass
class Object:
    type: Type
    const: bool
    cells: dict  # Flat row-major offsets. An absent element contains typed zero.


@dataclass
class Ref:
    obj: Object
    offset: int = 0
    depth: int = 0

    def index(self, index):
        shape = self.obj.type.dims
        require(self.depth < len(shape), "index on a scalar")
        extent = shape[self.depth]
        require(0 <= index < extent, f"index {index} out of bounds for extent {extent}")
        stride = math.prod(shape[self.depth + 1:])
        return Ref(self.obj, self.offset + index * stride, self.depth + 1)


def declaration(words, global_object):
    require(len(words) >= 3, "incomplete object declaration")
    name, typename, qualifier, *entries = words
    valid = (name.startswith("@") and NAME.fullmatch(name[1:]) if global_object
             else LOCAL.fullmatch(name))
    require(valid, f"invalid storage name {name!r}")
    dtype = parse_type(typename)
    require(qualifier in ("var", "const"), "expected var or const")
    capacity = math.prod(dtype.dims)
    cells = {}
    for entry in entries:
        offset, sep, text = entry.partition("=")
        require(sep and re.fullmatch(r"[0-9]+", offset), "expected offset=value")
        index = int(offset)
        require(index < capacity and index not in cells, "invalid initializer offset")
        cells[index] = literal(dtype.base, text).value
    return name, Object(dtype, qualifier == "const", cells)


@dataclass
class Instruction:
    line: int
    op: str
    arg: object = None


@dataclass
class Function:
    name: str
    result: str
    params: list
    slots: set
    code: list = field(default_factory=list)
    labels: dict = field(default_factory=dict)


def function_header(words):
    require(len(words) >= 2 and len(words) % 2 == 0, "invalid function header")
    name, result, *params = words
    require(NAME.fullmatch(name) and result in TYPES | {"void"}, "invalid function signature")
    args = []
    slots = set()
    for slot, dtype in zip(params[::2], params[1::2]):
        require(LOCAL.fullmatch(slot) and slot not in slots, "invalid or duplicate parameter")
        slots.add(slot)
        args.append((slot, parse_type(dtype, parameter=True)))
    return Function(name, result, args, slots)


def instruction(fn, line, op, args):
    arg = None
    if op == "local":
        slot, obj = declaration(args, False)
        require(slot not in fn.slots, f"duplicate slot {slot}")
        fn.slots.add(slot)
        arg = slot, obj
    elif op == "push":
        require(len(args) == 2, "expected push TYPE VALUE")
        arg = literal(*args)
    elif op in {"index", "load", "store", "drop", "ret"}:
        require(not args, f"{op} takes no operands")
    elif op in BRANCHES | {"label", "addr", "call", "binary", "unary"}:
        require(len(args) == 1, f"{op} takes one operand")
        arg = args[0]
        if op == "label":
            require(NAME.fullmatch(arg) and arg not in fn.labels, f"invalid or duplicate label {arg}")
            fn.labels[arg] = len(fn.code)
            return
        if op == "unary":
            require(arg in ("-", "!"), "unknown unary operator")
        if op == "binary":
            require(arg in ARITHMETIC or arg in COMPARE or arg in ("/", "%"), "unknown binary operator")
    else:
        raise Fault(f"unknown opcode {op!r}")
    fn.code.append(Instruction(line, op, arg))


def read_program(stream):
    objects, functions = {}, {}
    fn = None
    header = False
    line = 1
    try:
        for line, text in enumerate(stream, 1):
            words = text.split()
            if not words:
                continue
            op, *args = words
            if not header:
                require(words == ["cact-ir", "1"], "expected cact-ir 1")
                header = True
            elif op == "func" and fn is None:
                fn = function_header(args)
                require(fn.name not in functions and fn.name not in BUILTINS, "duplicate function")
                functions[fn.name] = fn
            elif op == "end" and fn is not None:
                require(not args, "end takes no operands")
                fn = None
            elif op == "global" and fn is None:
                name, obj = declaration(args, True)
                require(name not in objects, f"duplicate global {name}")
                objects[name] = Ref(obj)
            elif fn is not None:
                instruction(fn, line, op, args)
            else:
                raise Fault(f"unexpected {op!r} outside a function")
        require(header and fn is None, "incomplete IR file")
        main = functions.get("main")
        require(main and main.result == "int" and not main.params, "missing int main()")
        for fn in functions.values():
            for ins in fn.code:
                line = ins.line
                if ins.op in BRANCHES:
                    require(ins.arg in fn.labels, f"undefined label {ins.arg}")
                    ins.arg = fn.labels[ins.arg]
                elif ins.op == "addr":
                    require(ins.arg in fn.slots or ins.arg in objects, f"undefined object {ins.arg}")
                elif ins.op == "call":
                    require(ins.arg in functions or ins.arg in BUILTINS, f"undefined function {ins.arg}")
    except ValueError as error:
        raise Fault(f"{line}: error: {error}") from None
    return objects, functions


class Input:
    def __init__(self, stream):
        self.stream = stream
        self.pending = b""

    def get(self, base):
        if base == "char":
            if self.pending:
                data, self.pending = self.pending[:1], self.pending[1:]
            else:
                data = self.stream.read(1)
            require(data, "end of input reading char")
            byte = data[0]
            return Scalar(base, byte if byte < 128 else byte - 256)
        while True:
            if not self.pending:
                self.pending = self.stream.readline()
                require(self.pending, f"end of input reading {base}")
            self.pending = self.pending.lstrip()
            if self.pending:
                break
        token = (INT if base == "int" else REAL).match(self.pending)
        require(token, f"invalid {base} input")
        self.pending = self.pending[token.end():]
        return literal(base, token[0].decode("ascii"))


def scalar(value, base=None):
    require(isinstance(value, Scalar), "expected a scalar value")
    require(base is None or value.base == base, f"expected {base}, found {value.base}")
    return value


def scalar_ref(value):
    require(isinstance(value, Ref) and value.depth == len(value.obj.type.dims),
            "expected a scalar address")
    return value


def binary(op, lhs, rhs):
    left = scalar(lhs)
    a, b = left.value, scalar(rhs, left.base).value
    require(left.base != "bool", f"invalid bool operand to {op}")
    if op in COMPARE:
        return Scalar("bool", COMPARE[op](a, b))
    if op in ARITHMETIC:
        result = ARITHMETIC[op](a, b)
    else:
        require(b != 0, "division by zero")
        if left.base in BOUNDS:
            # CACT truncates toward zero. Python // rounds toward minus infinity.
            quotient = abs(a) // abs(b)
            if (a < 0) != (b < 0):
                quotient = -quotient
            checked(left.base, quotient)
            result = quotient if op == "/" else a - quotient * b
        else:
            require(op == "/", "remainder requires integer operands")
            result = a / b
    return Scalar(left.base, checked(left.base, result))


@dataclass
class Frame:
    fn: Function
    locals: dict = field(default_factory=dict)
    stack: list = field(default_factory=list)
    pc: int = 0

    def pop(self):
        require(self.stack, "operand stack underflow")
        return self.stack.pop()


def call_frame(fn, caller):
    frame = Frame(fn)
    for slot, dtype in reversed(fn.params):
        value = caller.pop()
        if dtype.dims:
            require(isinstance(value, Ref), "expected array argument")
            actual = value.obj.type
            require(dtype.accepts(Type(actual.base, actual.dims[value.depth:])), "array argument mismatch")
            frame.locals[slot] = value
        else:
            number = scalar(value, dtype.base).value
            frame.locals[slot] = Ref(Object(dtype, False, {0: number}))
    return frame


def builtin(name, frame, input_stream, output):
    action, base = name.split("_")
    if action == "get":
        frame.stack.append(input_stream.get(base))
        return
    value = scalar(frame.pop(), base).value
    if base == "char":
        data = bytes([value & 255])
    elif base == "bool":
        data = b"true\n" if value else b"false\n"
    else:
        text = str(value) if base == "int" else format(value, ".6g")
        data = (text + "\n").encode("ascii")
    output.write(data)
    output.flush()


def execute(globals_, functions, input_stream, output):
    frames = [Frame(functions["main"])]
    while frames:
        frame = frames[-1]
        if frame.pc >= len(frame.fn.code):
            raise Fault(f"error: {frame.fn.name} reached its end without ret")
        ins = frame.fn.code[frame.pc]
        frame.pc += 1
        op, arg = ins.op, ins.arg
        try:
            if op == "local":
                name, obj = arg
                frame.locals[name] = Ref(Object(obj.type, obj.const, obj.cells.copy()))
            elif op == "push":
                frame.stack.append(arg)
            elif op == "addr":
                storage = globals_ if arg.startswith("@") else frame.locals
                require(arg in storage, f"unallocated object {arg}")
                frame.stack.append(storage[arg])
            elif op == "index":
                i = scalar(frame.pop(), "int").value
                ref = frame.pop()
                require(isinstance(ref, Ref), "index requires an address")
                frame.stack.append(ref.index(i))
            elif op == "load":
                ref = scalar_ref(frame.pop())
                base = ref.obj.type.base
                frame.stack.append(Scalar(base, ref.obj.cells.get(ref.offset, ZERO[base])))
            elif op == "store":
                value = frame.pop()
                ref = scalar_ref(frame.pop())
                require(not ref.obj.const, "assignment to a constant")
                ref.obj.cells[ref.offset] = scalar(value, ref.obj.type.base).value
            elif op == "drop":
                frame.pop()
            elif op == "unary":
                value = scalar(frame.pop())
                if arg == "!":
                    frame.stack.append(Scalar("bool", not scalar(value, "bool").value))
                else:
                    require(value.base != "bool", "negation requires a numeric scalar")
                    frame.stack.append(Scalar(value.base, checked(value.base, -value.value)))
            elif op == "binary":
                right = frame.pop()
                frame.stack.append(binary(arg, frame.pop(), right))
            elif op == "jump":
                frame.pc = arg
            elif op in ("brtrue", "brfalse"):
                if scalar(frame.pop(), "bool").value == (op == "brtrue"):
                    frame.pc = arg
            elif op == "call":
                if arg in BUILTINS:
                    builtin(arg, frame, input_stream, output)
                else:
                    frames.append(call_frame(functions[arg], frame))
            elif op == "ret":
                value = None
                if frame.fn.result != "void":
                    value = scalar(frame.pop(), frame.fn.result)
                require(not frame.stack, "unbalanced operand stack at return")
                frames.pop()
                if not frames:
                    return value.value
                if value is not None:
                    frames[-1].stack.append(value)
        except Fault as error:
            raise Fault(f"{ins.line}: error: {frame.fn.name}: {error}") from None


def main():
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} file.ir", file=sys.stderr)
        return 2
    try:
        with open(sys.argv[1], encoding="utf-8") as source:
            objects, functions = read_program(source)
        return execute(objects, functions, Input(sys.stdin.buffer), sys.stdout.buffer)
    except OSError as error:
        print(f"{sys.argv[1]}: error: {error.strerror}", file=sys.stderr)
        return 2
    except ValueError as error:
        print(f"{sys.argv[1]}:{error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
