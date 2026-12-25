#!/usr/bin/env python3
"""PR2 semantic checks, standalone IR execution, and comparisons against native C."""

import argparse
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


TEST = Path(__file__).resolve().parent

# Each rejected program exercises a rule past the parser, except the last two
# which check that the PR2 entry point still reports lexer and parser locations.
REJECT = {
    "forward_function": ("int main(){return later();} int later(){return 1;}", "undeclared function"),
    "forward_global": ("int f(){return x;} int x; int main(){return f();}", "undeclared variable"),
    "sibling_scope": ("int main(){{int x;} {return x;}}", "undeclared variable"),
    "duplicate_param": ("void f(int x,int x){} int main(){return 0;}", "redeclaration"),
    "builtin_redefinition": ("void print_int(int a){} int main(){return 0;}", "redefinition"),
    "missing_else": ("int main(){if(true)return 1;}", "has no return"),
    "loop_may_skip": ("int main(){while(true)return 1;}", "has no return"),
    "empty_return": ("int main(){return;}", "missing return value"),
    "void_return_call": ("void f(){} void g(){return f();} int main(){return 0;}", "void function"),
    "void_rhs": ("void f(){} int main(){int x;x=f();return x;}", "found void"),
    "unreachable_bad_return": ("int main(){return 1;return false;}", "found bool"),
    "break": ("int main(){break;return 0;}", "outside a loop"),
    "continue": ("int main(){continue;return 0;}", "outside a loop"),
    "logical_number": ("int main(){if(1 && true)return 1;return 0;}", "expected bool"),
    "short_circuit_checked": ("int main(){if(true || missing())return 1;return 0;}", "undeclared function"),
    "negate_number": ("int main(){if(!7)return 1;return 0;}", "expected bool"),
    "bool_arithmetic": ("int main(){return true+false;}", "numeric scalar"),
    "bool_comparison": ("int main(){if(true < false)return 1;return 0;}", "numeric scalar"),
    "signed_bool": ("bool flag=-true; int main(){return 0;}", "cannot have a sign"),
    "float_mod": ("float f(){return 4.f%2.f;} int main(){return 0;}", "remainder"),
    "float_suffix": ("float x=1.0; int main(){return 0;}", "found double"),
    "char_as_int": ("int main(){return 'a'+1;}", "expected char"),
    "overflow_literal": ("int a=2147483648; int main(){return 0;}", "integer literal out of range"),
    "zero_extent": ("int x[0]; int main(){return 0;}", "extent must be positive"),
    "assign_array": ("int a[2],b[2]; int main(){a=b;return 0;}", "whole array"),
    "const_element": ("const int a[1]={}; int main(){a[0]=2;return 0;}", "assignment to a constant"),
    "scalar_subscript": ("int main(){int a;return a[0];}", "too many indices"),
    "extra_subscript": ("int main(){int a[1];return a[0][0];}", "too many indices"),
    "outer_shape": ("void f(int a[2][3]){} int main(){int a[1][3];f(a);return 0;}", "expected int[2][3]"),
    "inner_shape": ("void f(int a[][2]){} int main(){int a[2][1];f(a);return 0;}", "expected int[][2]"),
    "argument_rank": ("void f(int a[]){} int main(){int a[2][2];f(a);return 0;}", "found int[2][2]"),
    "index_is_integer": ("int main(){int a[2];return a[true];}", "expected int"),
    "partial_array_return": ("int main(){int a[2][2];return a[1];}", "found int[2]"),
    "mixed_init": ("int a[2][2]={1,{2}}; int main(){return 0;}", "scalar initializer"),
    "mixed_init_reverse": ("int a[2][2]={{1},2}; int main(){return 0;}", "requires braces"),
    "short_nesting": ("int a[2][2][2]={{1,2}}; int main(){return 0;}", "requires braces"),
    "excess_flat": ("int a[2][2]={1,2,3,4,5}; int main(){return 0;}", "too many"),
    "excess_row": ("int a[2][2]={{1,2,3}}; int main(){return 0;}", "too many"),
    "extra_braces": ("int a[2]={{1}}; int main(){return 0;}", "scalar initializer"),
    "const_forward_write": ("""
        void set(int x[]){x[0]=7;}
        void pass(int rows[][2]){set(rows[1]);}
        const int a[2][2]={};
        int main(){pass((a));return 0;}
    """, "constant array argument"),
    "const_recursive_alias": ("""
        void f(int x[],int y[],int n){if(n>0) f(y,x,n-1); else x[0]=3;}
        int main(){int x[1];const int y[1]={};f(x,y,1);return 0;}
    """, "constant array argument"),
    "bad_token": ("int main(){\n return @0;}", ":2:9: error:"),
    "missing_semicolon": ("int main(){\n return 0\n}", ":3:1: error:"),
}

# (source, stdin, expected stdout, process status)
RUN = {
    "recursive_frames": ("""
        int fact(int n){if(n<2)return 1;return n*fact(n-1);}
        int main(){print_int(fact(6));return fact(5);}
    """, b"", b"720\n", 120),
    "deep_calls": ("""
        int depth(int n){if(n==0)return 7;return depth(n-1);}
        int main(){return depth(1200);}
    """, b"", b"", 7),
    "slices_and_value_params": ("""
        int set(int row[3],int x){x=x+1;row[1]=x;return x;}
        void change(int a[][3],int x){set(a[1],x);}
        int main(){int a[2][3]={{1},{2}};int x=7;change(a,x);
                   print_int(a[1][1]);print_int(a[0][1]);return x;}
    """, b"", b"8\n0\n", 7),
    "const_view": ("""
        const int a[2][3]={{2},{3,4}};
        int read(int x[]){return x[1];}
        int f(int x[][3]){return read(x[1]);}
        int main(){return f(a);}
    """, b"", b"", 4),
    "local_reset_shadow_and_loop_targets": ("""
        int x=90;
        int main(){
            int i=0,sum=0;
            while(i<3){
                int x[2]={4}; x[1]=x[1]+1;
                i=i+1;int j=0;
                while(true){j=j+1;if(j==2)continue;if(j==4)break;sum=sum+j;}
                if(i==2)continue;sum=sum+x[0]+x[1];
            }
            print_int(x);return sum;
        }
    """, b"", b"90\n", 22),
    "array_layout": ("""
        int a[2][2][2]={1,2,3,4,5}; int b[2][2][2]={{{1},{}},{{},{7}}};
        int main(){print_int(a[1][0][0]);print_int(a[1][1][0]);
                   print_int(b[1][1][0]);return b[0][0][1];}
    """, b"", b"5\n0\n7\n", 0),
    "short_circuit": ("""
        int calls;bool hit(){calls=calls+1;return true;}
        int main(){int a[1];if(true||hit()) ;if(false&&a[-1]>0) ;
                   if(false||!!hit()&&a[0]==0)print_int(calls);return calls;}
    """, b"", b"1\n", 1),
    "snapshot_before_call": ("""
        int g=2;int inc(){g=g+5;return g;}
        int main(){print_int(g+inc());return g;}
    """, b"", b"9\n", 7),
    "same_function_and_object_name": ("""
        int f=7;int f(int f){return f+1;}
        int main(){print_int(f(f));return f;}
    """, b"", b"8\n", 7),
    "numeric_io": ("""
        int main(){float f;double d;int i;i=get_int();f=get_float();d=get_double();
                   print_float(f);print_double(d);print_bool(!false);return i;}
    """, b" -5  .125 \n +4.5e-2\n", b"0.125\n0.045\ntrue\n", 251),
    "char_io": (r"""
        char echo(char x){print_char(x);return '\n';}
        int main(){char c;c=get_char();print_char(echo(c));return 0;}
    """, b"Z", b"Z\n", 0),
    "mixed_char_int_input": ("""
        int main(){int i;i=get_int();print_char(get_char());return i;}
    """, b"21!", b"!", 21),
    "signed_division": ("""
        int main(){print_int(-7/3);print_int(-7%3);print_int(7%-3);return 0;}
    """, b"", b"-2\n-1\n1\n", 0),
    "int32_min": ("""
        int a=-0x80000000;int main(){print_int(a);print_int(-2147483648);return 0;}
    """, b"", b"-2147483648\n-2147483648\n", 0),
    "float_precision": ("""
        int main(){float f=16777216.f;double d=16777216.0;
                   print_float((f+1.f)-f);print_double((d+1.0)-d);return 0;}
    """, b"", b"0\n1\n", 0),
    "typed_zero": ("""
        int main(){float a[2];double d;bool b;print_float(-a[1]);print_double(-d);
                   print_bool(b);return 0;}
    """, b"", b"-0\n-0\nfalse\n", 0),
    "all_paths_return": ("""
        int f(bool b){if(b){return 3;}else {if(b)return 1;else return 2;}}
        int main(){return f(false);}
    """, b"", b"", 2),
}

RUNTIME_ERRORS = {
    "inner_bound": ("int a[2][2]; int main(){return a[0][2];}", "out of bounds"),
    "negative_bound": ("int a[2]; int main(){return a[-1];}", "out of bounds"),
    "slice_bound": ("int f(int a[]){return a[2];} int main(){int b[2][2];return f(b[0]);}", "out of bounds"),
    "add_overflow": ("int main(){return 2147483647+1;}", "int overflow"),
    "division_overflow": ("int main(){return -2147483648/-1;}", "int overflow"),
    "multiply_overflow": ("int main(){return 65536*65536;}", "int overflow"),
    "float_overflow": ("int main(){print_float(3.4e38f*2.f);return 0;}", "float overflow"),
    "char_overflow": ("int main(){print_char('z'+'z');return 0;}", "char overflow"),
    "zero_divisor": ("int main(){return 1/0;}", "division by zero"),
    "empty_input": ("int main(){return get_int();}", "end of input"),
}

BAD_IR = {
    "version": ("cact-ir 2", "expected cact-ir 1"),
    "unterminated": ("cact-ir 1\nfunc main int\npush int 0\nret", "incomplete IR"),
    "label": ("cact-ir 1\nfunc main int\njump nowhere\nend", "undefined label"),
    "unreachable_bad_op": ("cact-ir 1\nfunc main int\npush int 0\nret\ninvented\nend", "unknown opcode"),
    "literal": ("cact-ir 1\nfunc main int\npush bool 3\nret\nend", "invalid bool literal"),
    "initializer": ("cact-ir 1\nglobal @a int[1] var 1=2", "initializer offset"),
    "unknown_object": ("cact-ir 1\nfunc main int\naddr %x\nret\nend", "undefined object"),
    "unknown_call": ("cact-ir 1\nfunc main int\ncall absent\nret\nend", "undefined function"),
    "underflow": ("cact-ir 1\nfunc main int\nbinary +\nret\nend", "stack underflow"),
    "wrong_type": ("cact-ir 1\nfunc main int\npush float 2\nret\nend", "expected int"),
    "const_store": ("cact-ir 1\nglobal @x int const\nfunc main int\naddr @x\npush int 3\nstore\nend",
                    "assignment to a constant"),
}

INPUTS = {
    "1-return.c": [b""], "8-controlflow.c": [b""],
    "11-comp.c": [b"-1\n", b"0\n", b"1\n", b"6\n", b"28\n", b"100\n"],
    "12-intpi.c": [b"-1\n", b"0\n", b"1\n", b"2.5\n", b"10\n", b"1000\n"],
}


def run(args, data=b"", timeout=15):
    return subprocess.run(args, input=data, capture_output=True, timeout=timeout)


def verify(result, status, stdout=b"", error=None):
    ok = result.returncode == status and (stdout is None or result.stdout == stdout)
    ok = ok and (error.encode() in result.stderr if error else not result.stderr)
    if not ok:
        raise AssertionError(f"{result.args}\nexpected status {status}, stdout {stdout!r}, diagnostic {error!r}"
                             f"\ngot status {result.returncode}, stdout {result.stdout!r}, stderr {result.stderr!r}")


class Checks:
    def __init__(self, args, temp):
        self.cc = args.compiler.resolve()
        self.vm = args.interpreter.resolve()
        self.gcc = args.cc
        self.temp = temp
        self.source = temp / "example with spaces.cact"
        self.ir = temp / "example with spaces.ll"

    def semantic(self, path):
        match = re.match(r"\d+_(true|false)_", path.name)
        if not match:
            raise ValueError(f"unknown sample name {path.name}")
        allowed = match[1] == "true"
        verify(run([self.cc, path, "-o", self.temp / "sample.s"]),
               0 if allowed else 1, error=None if allowed else ": error:")

    def reject(self, source, diagnostic):
        self.source.write_text(source)
        verify(run([self.cc, self.source]), 1, error=diagnostic)

    def execute(self, source, data, stdout, status, diagnostic=None):
        self.source.write_text(source)
        verify(run([self.cc, self.source, "-emit-IR", "-o", self.ir]), 0)
        self.source.unlink()
        verify(run([self.vm, self.ir], data), status, stdout, diagnostic)

    def invalid_ir(self, ir, diagnostic):
        self.ir.write_text(ir)
        verify(run([self.vm, self.ir]), 1, error=diagnostic)

    def command_line(self):
        self.source.write_text("int main(){return 83;}")
        emitted = run([self.cc, "-emit-IR", self.source])
        verify(emitted, 0, stdout=None)
        verify(run([self.cc, self.source, "-emit-IR", "-o", self.ir]), 0)
        if self.ir.read_bytes() != emitted.stdout:
            raise AssertionError("stdout and file IR differ")
        verify(run([self.vm, self.ir]), 83)
        verify(run([self.cc, self.source, "-S", "-emit-IR", "-o", self.ir]), 2, error="Usage:")
        verify(run([self.cc, self.source, "-emit-IR", "-o", self.source]), 2, error="overwrite input")
        verify(run([self.cc, self.source, "-emit-IR", "-o", self.temp]), 2, error="cannot write IR")
        self.source.write_text("int main(){return missing;}")
        verify(run([self.cc, self.source, "-emit-IR", "-o", self.ir]), 1, error="undeclared variable")
        if self.ir.read_bytes() != emitted.stdout:
            raise AssertionError("failed analysis changed the previous IR output")

    def differential(self, source, data):
        ir = self.temp / (source.stem + ".ll")
        exe = self.temp / (source.stem + ".gcc")
        if not exe.exists():
            verify(run([self.cc, source, "-emit-IR", "-o", ir]), 0)
            verify(run([self.gcc, "-std=c11", "-O0", "-x", "c", "-include", TEST / "cactio.c",
                        source, "-o", exe]), 0)
        reference = run([exe], data)
        verify(run([self.vm, ir], data), reference.returncode, reference.stdout)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, default=TEST.parent / "build/compiler")
    parser.add_argument("--interpreter", type=Path, default=TEST.parent / "build/interpreter")
    parser.add_argument("--cc", default="gcc", help="native C compiler used for differential tests")
    parser.add_argument("--suite", choices=("all", "semantic", "interpreter", "regressions"), default="all")
    parser.add_argument("--verbose", action="store_true")
    args = parser.parse_args()
    tests = unittest.TestSuite()

    def add(name, fn, *values):
        def check():
            fn(*values)
        check.__name__ = name
        tests.addTest(unittest.FunctionTestCase(check))

    with tempfile.TemporaryDirectory(prefix="cact-pr2-") as work:
        checks = Checks(args, Path(work))
        if args.suite in ("all", "semantic"):
            sources = sorted((TEST / "samples_semantic").glob("*.cact"))
            if not sources:
                parser.error("no course semantic samples found")
            for source in sources:
                add(source.name, checks.semantic, source)
        if args.suite in ("all", "interpreter"):
            for name, inputs in INPUTS.items():
                for data in inputs:
                    add(f"{name} stdin={data!r}", checks.differential, TEST / "samples_interpreter" / name, data)
        if args.suite in ("all", "regressions"):
            for name, values in REJECT.items():
                add(name, checks.reject, *values)
            for name, values in RUN.items():
                add(name, checks.execute, *values)
            for name, (source, message) in RUNTIME_ERRORS.items():
                add(name, checks.execute, source, b"", b"", 1, message)
            for name, values in BAD_IR.items():
                add(name, checks.invalid_ir, *values)
            add("IR command line", checks.command_line)
        result = unittest.TextTestRunner(verbosity=2 if args.verbose else 1).run(tests)
        return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    raise SystemExit(main())
