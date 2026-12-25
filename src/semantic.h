#pragma once

#include "CACT2Parser.h"
#include "ir.h"

#include <stdexcept>
#include <string>

class SourceError : public std::runtime_error {
public:
    SourceError(size_t line, size_t column, const std::string& message)
        : std::runtime_error(std::to_string(line) + ":" + std::to_string(column + 1) +
                             ": error: " + message) {}
};

ir::Program compileProgram(CACT2Parser::CompUnitContext* tree);
