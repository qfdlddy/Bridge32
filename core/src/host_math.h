#pragma once

#include <cstdint>

namespace zb {

class GuestMemory;
class GuestThread;

// Handles fast-SVC native host transcendental math (ZB_FAST_MATH_F32_INDEX, ZB_FAST_MATH_F64_INDEX)
// and bulk string scans (ZB_FAST_STR_OP_INDEX).
bool handle_fast_math_op(GuestMemory& mem, std::uint32_t index, GuestThread& thread);
bool handle_fast_str_op(GuestMemory& mem, GuestThread& thread);

}  // namespace zb
