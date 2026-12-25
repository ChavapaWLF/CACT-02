#pragma once

#include "ir.h"

std::string emitAssembly(const ir::Program& program, int optimization);
