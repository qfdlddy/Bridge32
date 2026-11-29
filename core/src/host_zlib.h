#pragma once

#include <cstdint>

namespace zb {

class GuestMemory;
class GuestThread;

// Handles fast-SVC native host zlib calls (ZB_FAST_ZLIB_CRC32_INDEX .. ZB_FAST_ZLIB_OP_INDEX).
// Sets thread.regs()[3] = 1 when handled (result in regs()[0]), or 0 to ask guest libzbcompat.so
// to fall back to sysroot/system/lib/libz.so.
bool handle_fast_zlib_op(GuestMemory& mem, std::uint32_t index, GuestThread& thread);

}  // namespace zb
