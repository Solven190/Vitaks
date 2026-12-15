/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

#include <catch2/catch_test_macros.hpp>

#include "./testenv.h"

using namespace Dynarmic;

namespace {

// Halts the Jit from inside a data-memory callback, the way a
// coprocessor cache-maintenance callback or an external
// HaltExecution lands mid-block. Execution must then stop at the
// next block boundary, not run on through linked/RSB jumps until
// the tick quantum expires.
class ArmHaltTestEnv : public ArmTestEnv {
public:
    A32::Jit* jit = nullptr;
    bool halt_on_read = false;
    u32 reads = 0;

    std::uint32_t MemoryRead32(u32 vaddr) override {
        if (vaddr == 0x1000) {
            reads++;
            if (halt_on_read && jit != nullptr) {
                jit->HaltExecution(HaltReason::UserDefined1);
            }
            return 41;
        }
        return ArmTestEnv::MemoryRead32(vaddr);
    }
};

}  // namespace

TEST_CASE("arm: halt stops at linked block boundary", "[arm][A32]") {
    ArmHaltTestEnv test_env;
    A32::Jit jit{A32::UserConfig{&test_env}};
    test_env.jit = &jit;
    test_env.halt_on_read = true;
    test_env.code_mem = {
        0xe5910000,  // ldr r0, [r1]
        0xe2800001,  // add r0, r0, #1
        0xeafffffc,  // b 0
    };

    jit.SetCpsr(0x000001d0);  // User-mode
    jit.Regs()[1] = 0x1000;

    // A quantum far larger than one loop iteration: only the halt
    // check at the LinkBlock terminal can stop the first pass.
    test_env.ticks_left = 100000;
    const HaltReason hr = jit.Run();

    REQUIRE(Has(hr, HaltReason::UserDefined1));
    REQUIRE(test_env.reads == 1);
    REQUIRE(jit.Regs()[0] == 42);
    REQUIRE(jit.Regs()[15] == 0x00000000);
}

TEST_CASE("arm: halt stops at RSB return boundary", "[arm][A32]") {
    ArmHaltTestEnv test_env;
    A32::Jit jit{A32::UserConfig{&test_env}};
    test_env.jit = &jit;
    test_env.code_mem = {
        0xeb000001,  // bl 12
        0xe2800001,  // add r0, r0, #1
        0xeafffffe,  // b 8
        0xe5910000,  // ldr r0, [r1]
        0xe12fff1e,  // bx lr
    };

    jit.SetCpsr(0x000001d0);  // User-mode
    jit.Regs()[1] = 0x1000;

    // Warm up so the return block is compiled and the RSB entry
    // points straight at it; the run ends at the self-branch when
    // the small quantum expires.
    test_env.ticks_left = 10;
    jit.Run();
    REQUIRE(jit.Regs()[0] == 42);

    jit.Regs()[0] = 0;
    jit.Regs()[15] = 0;
    test_env.reads = 0;
    test_env.halt_on_read = true;
    test_env.ticks_left = 100000;
    const HaltReason hr = jit.Run();

    // The halt raised by the load stops the RSB-predicted return:
    // the add after the call has not run yet.
    REQUIRE(Has(hr, HaltReason::UserDefined1));
    REQUIRE(test_env.reads == 1);
    REQUIRE(jit.Regs()[0] == 41);
    REQUIRE(jit.Regs()[15] == 0x00000004);
}
