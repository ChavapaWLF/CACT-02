#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "antlr4-runtime.h"
#include "CACTLexer.h"
#include "CACTParser.h"
#include "CACT2Lexer.h"
#include "semantic.h"

namespace {

class ThrowingErrorListener final : public antlr4::BaseErrorListener {
public:
    void syntaxError(antlr4::Recognizer*, antlr4::Token*, size_t line,
                     size_t column, const std::string& message,
                     std::exception_ptr) override {
        throw SourceError(line, column, message);
    }
};

struct Options {
    std::string source, output;
    bool syntaxOnly = false, emitIR = false;

    bool parse(int argc, const char* argv[]) {
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--syntax-only" && !syntaxOnly) syntaxOnly = true;
            else if (arg == "-emit-IR" && !emitIR) emitIR = true;
            else if (arg == "-o" && output.empty() && i + 1 < argc && argv[i + 1][0]) output = argv[++i];
            else if (!arg.empty() && arg.front() != '-' && source.empty()) source = arg;
            else return false;
        }
        return !source.empty() && !(syntaxOnly && emitIR) && (output.empty() || emitIR);
    }
};

template <class Lexer, class Parser, class Action>
void parse(antlr4::ANTLRInputStream& input, Action action) {
    ThrowingErrorListener errors;
    Lexer lexer(&input);
    lexer.removeErrorListeners();
    lexer.addErrorListener(&errors);
    antlr4::CommonTokenStream tokens(&lexer);
    Parser parser(&tokens);
    parser.removeErrorListeners();
    parser.addErrorListener(&errors);
    action(parser.compUnit());
}

} // namespace

int main(int argc, const char* argv[]) {
    Options options;
    if (!options.parse(argc, argv)) {
        std::cerr << "Usage: " << argv[0] << " <source.cact> [--syntax-only | -emit-IR [-o file]]\n";
        return 2;
    }

    try {
        std::ifstream source(options.source, std::ios::binary);
        if (!source) {
            std::cerr << options.source << ": error: cannot open input file\n";
            return 2;
        }
        source.exceptions(std::ios::badbit);
        antlr4::ANTLRInputStream input(source);
        if (options.syntaxOnly) {
            parse<CACTLexer, CACTParser>(input, [](auto*) {});
            return 0;
        }
        std::string ir;
        parse<CACT2Lexer, CACT2Parser>(input, [&](auto* tree) { ir = compileProgram(tree); });
        if (!options.emitIR) return 0;
        if (options.output.empty()) {
            std::cout << ir << std::flush;
            return std::cout ? 0 : 2;
        }
        std::error_code ec;
        if (std::filesystem::equivalent(options.source, options.output, ec)) {
            std::cerr << options.output << ": error: output would overwrite input\n";
            return 2;
        }
        std::ofstream output(options.output);
        output << ir;
        output.close();
        if (!output) {
            std::cerr << options.output << ": error: cannot write IR\n";
            return 2;
        }
        return 0;
    } catch (const SourceError& error) {
        std::cerr << options.source << ':' << error.what() << '\n';
        return 1;
    } catch (const std::exception& error) {
        std::cerr << options.source << ": error: " << error.what() << '\n';
        return 2;
    }
}
