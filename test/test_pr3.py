#!/usr/bin/env python3
"""Compile CACT to RV64, link the course runtime and execute under Spike or QEMU."""

import argparse
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


TEST = Path(__file__).resolve().parent
RUNTIME = TEST / "libcactio.c"
BOOT = b"bbl loader\n"
BENCHMARKS = {
    "fib_subseq": b"250\n",
    "matrix": b"32 32 32 16\n",
    "tim_sort": b"1023\n",  # The input is the last index, not the element count.
}

# Each expected transcript ends with the process status, as in the course .out files.
REGRESSIONS = {
    "symbol_names": ("""
        int L0 = 3;
        int obj() { if (L0 > 0) return 2; return 3; }
        void printf(int x) { print_int(x); }
        char getchar() { return 'B'; }
        void putchar(char x) { print_char(x); }
        int main() {
            printf(obj());
            putchar(getchar());
            print_char(get_char());
            return 0;
        }
    """, b"A", b"2\nBA0\n"),
    "loop_lifetimes": ("""
        int main() {
            int i = 0, a = 3, b = 5, c = 7, d = 11, e = 13, f = 17;
            int g = 19, h = 23, j = 29, k = 31, l = 37, total = 0;
            while (i < 5) {
                total = total + a+b+c+d+e+f+g+h+j+k+l;
                int t = 1;
                i = i + t;
            }
            print_int(total);
            return i;
        }
    """, b"", b"975\n5\n"),
    "recursive_calls": ("""
        int f(int n) {
            int a[2] = {7, 11};
            if (n < 2) return a[n];
            return f(n - 2) + f(n - 1);
        }
        int main() { print_int(f(8)); return f(7); }
    """, b"", b"322\n199\n"),
    "large_frame": ("""
        double last(double v[], int i) { return v[i] + v[0]; }
        int main() {
            double a[1025] = {1.25};
            int i = 1024;
            a[i] = 3.5;
            print_double(last(a, i) + a[i-1]);
            return 0;
        }
    """, b"", b"4.750000\n0\n"),
    "aliased_rows": ("""
        void update(int a[], int b[]) {
            int old;
            old = a[1];
            b[1] = 9;
            print_int(a[1] - old);
        }
        int main() {
            int i = 0;
            while (i < 2) {
                int rows[2][3] = {{1}, {4, 5}};
                update(rows[i], rows[i]);
                i = i + 1;
            }
            return 0;
        }
    """, b"", b"9\n4\n0\n"),
    "side_effects": ("""
        int n;
        int next() { n = n + 1; return n; }
        int main() {
            print_int(next() * 0);
            if (true || next() > 0) print_int(n);
            if (false && next() > 0) return 5;
            if (next() > 3 && next() > 0 || next() >= 3) print_int(n);
            return n;
        }
    """, b"", b"0\n1\n3\n3\n"),
    "signed_arithmetic": ("""
        int main() {
            int x;
            x = get_int();
            print_int(-2147483648 / 16);
            print_int((x + 0) * (3 + 5));
            print_int(x / 8);
            print_int(x % 8);
            return x;
        }
    """, b"-25\n", b"-134217728\n-200\n-3\n-1\n231\n"),
    "floating_point": ("""
        float twice(float x) { return x + x; }
        double half(double x) { return x / 2.0; }
        int main() {
            float x;
            double y;
            x = twice(get_float());
            y = half(get_double());
            print_float(16777216.f + 1.f - 16777216.f);
            print_double(-0.0);
            if (x <= -3.f && y > 0.0 && y != 3.5) print_double(y);
            return 0;
        }
    """, b"-1.5 4.5\n", b"0.000000\n-0.000000\n2.250000\n0\n"),
    "byte_arrays": ("""
        bool flags[3] = {true, false, true};
        int main() {
            char letters[3] = {'a', 'b', 'c'};
            flags[1] = !flags[0];
            if (letters[1] < letters[2] && flags[2]) print_bool(flags[1]);
            return 0;
        }
    """, b"", b"false\n0\n"),
}

# The ninth floating argument uses an integer register. Later arguments spill
# to the stack. Call from both languages to check the layout independently.
MIXED_ARGS = """
    double mix(float a, double b, float c, double d, float e, double f, float g, double h,
               float i, int j, int k, int l, int m, int n, int o, int p, int q, double r, int v[]) {
        if (a+c+e+g+i != 25.f || j+k+l+m+n+o+p+q != 36 || v[1] != 19) return -1.0;
        return b+d+f+h+r;
    }
    int main() {
        int v[2] = {0, 19};
        if (mix(1.f,2.,3.f,4.,5.f,6.,7.f,8.,9.f,1,2,3,4,5,6,7,8,10.5,v) != 30.5) return 1;
        return get_int();
    }
"""
C_CALLER = """
    extern double mix(float,double,float,double,float,double,float,double,float,
                      int,int,int,int,int,int,int,int,double,int *);
    int get_int(void) {
        int v[] = {0, 19};
        return mix(1,2,3,4,5,6,7,8,9,1,2,3,4,5,6,7,8,10.5,v) == 30.5 ? 73 : 2;
    }
"""


def user_output(output):
    # The reference files include the boot banner from the course version of pk.
    return output[len(BOOT):] if output.startswith(BOOT) else output


def execute(runner, exe, data, measure=False):
    command = [runner]
    if runner == "spike":
        command.append("pk")
        if measure:
            command.append("-s")
    result = subprocess.run([*command, exe], input=data, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, timeout=180)
    output = result.stdout
    count = None
    if measure and runner == "spike":
        match = re.search(rb"(?m)^(\d+) instructions\r?$", output)
        if not match:
            raise AssertionError(f"missing Spike instruction count: {output[-300:]!r}")
        count = int(match[1])
        output = re.sub(rb"(?m)^\d+(?:\.\d+)? (?:ticks|cycles|instructions|CPI)\r?\n", b"", output)
    return user_output(output) + f"{result.returncode}\n".encode(), count


def compare(name, actual, expected):
    if actual != expected:
        pos = next((i for i, (a, b) in enumerate(zip(actual, expected)) if a != b),
                   min(len(actual), len(expected)))
        raise AssertionError(f"{name} differs at byte {pos}: expected {expected[pos:pos+100]!r}, "
                             f"got {actual[pos:pos+100]!r}")


def command_line(compiler, work):
    folder = work / "sources"
    folder.mkdir()
    source = folder / "space in name.cact"
    source.write_text("int main() { return 5 * 8; }")
    subprocess.run([compiler, source], cwd=work, check=True)
    default = work / "space in name.s"
    explicit = work / "explicit.s"
    subprocess.run([compiler, "-O0", source, "-o", explicit], cwd=work, check=True)
    compare("default -O0", default.read_bytes(), explicit.read_bytes())
    for invalid in ("return @0;", "return 1", "return undeclared;"):
        source.write_text("int main() {" + invalid + "}")
        result = subprocess.run([compiler, source, "-o", explicit], cwd=work, capture_output=True)
        if result.returncode <= 0 or not result.stderr:
            raise AssertionError(f"expected compiler diagnostic for {invalid!r}")
        compare("output after failed compilation", explicit.read_bytes(), default.read_bytes())


def run_suite(args, runner, work):
    compiler = args.compiler.resolve()
    gcc = ["riscv64-unknown-elf-gcc"] if runner == "spike" else ["riscv64-linux-gnu-gcc", "-static"]
    runtime = work / "runtime.o"
    subprocess.run([*gcc, "-c", RUNTIME, "-o", runtime], check=True)
    asm = work / "program.s"
    exe = work / "program"

    def compile_and_run(source, data, library=runtime, measure=False):
        subprocess.run([compiler, source, "-S", "-o", asm, "-" + args.opt], cwd=work, check=True)
        subprocess.run([*gcc, asm, library, "-o", exe], check=True)
        return execute(runner, exe, data, measure)

    if args.suite == "functional":
        sources = sorted((TEST / "samples_codegen_functional").glob("*.cact"))
        if not sources:
            raise AssertionError("no functional tests found")
        for source in sources:
            stdin = source.with_suffix(".in")
            actual, _ = compile_and_run(source, stdin.read_bytes() if stdin.exists() else b"")
            expected = user_output(source.with_suffix(".out").read_bytes())
            compare(source.name, actual, expected)
        return len(sources)
    if args.suite == "regressions":
        command_line(compiler, work)
        for name, (program, data, expected) in REGRESSIONS.items():
            source = work / (name + ".cact")
            source.write_text(program)
            actual, _ = compile_and_run(source, data)
            compare(name, actual, expected)
        source = work / "mixed_args.cact"
        source.write_text(MIXED_ARGS)
        caller = work / "caller.c"
        caller.write_text(C_CALLER)
        actual, _ = compile_and_run(source, b"", caller)
        compare(source.name, actual, b"73\n")
        return len(REGRESSIONS) + 2

    for name, data in BENCHMARKS.items():
        source = TEST / "samples_codegen" / (name + ".cact")
        actual, count = compile_and_run(source, data, measure=True)
        subprocess.run([*gcc, "-O0", "-ffp-contract=off", "-x", "c", "-include", RUNTIME,
                        source, "-o", exe], check=True)
        expected, gcc_count = execute(runner, exe, data, measure=True)
        compare(source.name, actual, expected)
        if count is not None:
            print(f"{name}: CACT -{args.opt} {count:,} instructions, GCC -O0 {gcc_count:,}")
    return len(BENCHMARKS)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, default=TEST.parent / "build/compiler")
    parser.add_argument("--suite", choices=("functional", "regressions", "performance"), required=True)
    parser.add_argument("--opt", choices=("O0", "O1", "O2"), default="O0")
    parser.add_argument("--runner", choices=("spike", "qemu-riscv64"))
    args = parser.parse_args()
    for runner, gcc in (("spike", "riscv64-unknown-elf-gcc"), ("qemu-riscv64", "riscv64-linux-gnu-gcc")):
        if args.runner and runner != args.runner:
            continue
        if shutil.which(runner) and shutil.which(gcc):
            with tempfile.TemporaryDirectory(prefix="cact-pr3-") as work:
                passed = run_suite(args, runner, Path(work))
            print(f"{args.suite} -{args.opt} ({runner}): {passed}/{passed} passed")
            return 0
    print("SKIP: missing RV64 cross compiler or simulator")
    return 77


if __name__ == "__main__":
    raise SystemExit(main())
