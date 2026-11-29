#pragma once

#include <array>  // dynarmic's coprocessor.h uses std::array without including it
#include <cstdint>
#include <optional>

#include <dynarmic/interface/A32/coprocessor.h>

namespace zb {

// Minimal stateless CP15 for user mode: thread ID registers stored in per-thread JitState slots
// so emitted MRC/MCR instructions are completely thread-independent.
//   MRC p15, 0, Rt, c13, c0, 3  -> TPIDRURO (slot 0, read-only for user mode, set via __ARM_NR_set_tls)
//   MRC/MCR p15, 0, Rt, c13, c0, 2 -> TPIDRURW (slot 1)
class Cp15 final : public Dynarmic::A32::Coprocessor {
public:
    static constexpr std::size_t kTpIdrUroSlot = 0;
    static constexpr std::size_t kTpIdrUrwSlot = 1;

    Cp15() = default;

    std::optional<Callback> CompileInternalOperation(bool two, unsigned opc1, Dynarmic::A32::CoprocReg CRd,
                                                     Dynarmic::A32::CoprocReg CRn, Dynarmic::A32::CoprocReg CRm,
                                                     unsigned opc2) override;
    CallbackOrAccessOneWord CompileSendOneWord(bool two, unsigned opc1, Dynarmic::A32::CoprocReg CRn,
                                               Dynarmic::A32::CoprocReg CRm, unsigned opc2) override;
    CallbackOrAccessTwoWords CompileSendTwoWords(bool two, unsigned opc, Dynarmic::A32::CoprocReg CRm) override;
    CallbackOrAccessOneWord CompileGetOneWord(bool two, unsigned opc1, Dynarmic::A32::CoprocReg CRn,
                                              Dynarmic::A32::CoprocReg CRm, unsigned opc2) override;
    CallbackOrAccessTwoWords CompileGetTwoWords(bool two, unsigned opc, Dynarmic::A32::CoprocReg CRm) override;
    std::optional<Callback> CompileLoadWords(bool two, bool long_transfer, Dynarmic::A32::CoprocReg CRd,
                                             std::optional<std::uint8_t> option) override;
    std::optional<Callback> CompileStoreWords(bool two, bool long_transfer, Dynarmic::A32::CoprocReg CRd,
                                              std::optional<std::uint8_t> option) override;
};

}  // namespace zb
