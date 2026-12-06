#pragma once

#include <cstdint>

namespace voterpool::Memory {

bool configure();

std::uint64_t residentMemoryBytes();

}  // namespace voterpool::Memory
