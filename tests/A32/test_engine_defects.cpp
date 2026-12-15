/* This file is part of the dynarmic project.
 * SPDX-License-Identifier: 0BSD
 */

#include <cstdint>
#include <limits>

#include <catch2/catch_test_macros.hpp>

#include "./testenv.h"
#include "dynarmic/frontend/A32/disassembler/disassembler.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/opt/passes.h"

using namespace Dynarmic;

namespace {

class DefectTestEnv : public ArmTestEnv {
public:
    A32::Jit* jit = nullptr;
    u32 exception_pc = 0xFFFF'FFFF;
    A32::Exception exception = A32::Exception::DecodeError;
    u32 fallback_pc = 0xFFFF'FFFF;
    size_t fallback_count = 0;
    u64 ticks_used = 0;

    void InterpreterFallback(u32 pc, size_t num_instructions) override {
        fallback_pc = pc;
        fallback_count = num_instructions;
        if (jit != nullptr) {
            jit->HaltExecution(HaltReason::UserDefined1);
        }
    }

    void ExceptionRaised(u32 pc, A32::Exception raised) override {
        exception_pc = pc;
        exception = raised;
        if (jit != nullptr) {
            jit->HaltExecution(HaltReason::UserDefined2);
        }
    }

    void AddTicks(std::uint64_t ticks) override {
        ticks_used += ticks;
        ArmTestEnv::AddTicks(ticks);
    }
};

}  // namespace

TEST_CASE("arm: coprocessor exception reports its own PC and state", "[arm][A32]") {
    DefectTestEnv test_env;
    A32::Jit jit{A32::UserConfig{&test_env}};
    test_env.jit = &jit;
    test_env.code_mem = {
        0xe3a00001,  // mov r0, #1
        0xee000e10,  // mcr p14, 0, r0, c0, c0, 0 (unclaimed)
        0xe3a00002,  // mov r0, #2
        0xeafffffe,  // b .
    };

    jit.SetCpsr(0x000001d0);
    test_env.ticks_left = 100;
    const HaltReason hr = jit.Run();

    REQUIRE(Has(hr, HaltReason::UserDefined2));
    REQUIRE(test_env.exception == A32::Exception::UndefinedInstruction);
    REQUIRE(test_env.exception_pc == 4);
    REQUIRE(jit.Regs()[15] == 4);
    REQUIRE(jit.Regs()[0] == 1);
}

TEST_CASE("arm: interpret terminal reports fallback once", "[arm][A32]") {
    DefectTestEnv test_env;
    A32::Jit jit{A32::UserConfig{&test_env}};
    test_env.jit = &jit;
    test_env.code_mem = {
        0xe3a00007,  // mov r0, #7
        0xf1080010,  // cps #16 (interpreted)
        0xe3a00009,  // mov r0, #9
        0xeafffffe,  // b .
    };

    jit.SetCpsr(0x000001d0);
    test_env.ticks_left = 100;
    const HaltReason hr = jit.Run();

    REQUIRE(Has(hr, HaltReason::UserDefined1));
    REQUIRE(test_env.fallback_pc == 4);
    REQUIRE(test_env.fallback_count == 1);
    REQUIRE(jit.Regs()[15] == 4);
    REQUIRE(jit.Regs()[0] == 7);
    REQUIRE(test_env.ticks_used <= 2);
}

TEST_CASE("arm: PLI executes as a hint", "[arm][A32]") {
    DefectTestEnv test_env;
    A32::Jit jit{A32::UserConfig{&test_env}};
    test_env.jit = &jit;
    test_env.code_mem = {
        0xf4d0f000,  // pli [r0]
        0xf6d0f100,  // pli [r0, r0, lsl #2]
        0xe3a00005,  // mov r0, #5
        0xeafffffe,  // b .
    };

    jit.SetCpsr(0x000001d0);
    test_env.ticks_left = 4;
    jit.Run();

    REQUIRE(jit.Regs()[0] == 5);
    REQUIRE(test_env.exception_pc == 0xFFFF'FFFF);
}

TEST_CASE("arm: add folding keeps the outer carry", "[arm][A32]") {
    DefectTestEnv test_env;
    A32::Jit jit{A32::UserConfig{&test_env}};
    test_env.jit = &jit;
    test_env.code_mem = {
        0xe3a0100a,  // mov r1, #10
        0xe2910000,  // adds r0, r1, #0
        0xe1520002,  // cmp r2, r2 (carry set)
        0xe2a00000,  // adc r0, r0, #0
        0xeafffffe,  // b .
    };

    jit.SetCpsr(0x000001d0);
    test_env.ticks_left = 5;
    jit.Run();

    REQUIRE(jit.Regs()[0] == 11);
}

TEST_CASE("ir: signed divide folding handles INT64_MIN / -1", "[ir]") {
    IR::Block block{IR::LocationDescriptor{0}};
    block.AppendNewInst(IR::Opcode::SignedDiv64,
                        {IR::Value{static_cast<u64>(std::numeric_limits<s64>::min())},
                         IR::Value{static_cast<u64>(-1)}});
    IR::Inst* div_inst = &block.back();
    block.AppendNewInst(IR::Opcode::Add64,
                        {IR::Value{div_inst}, IR::Value{u64{0}}, IR::Value{false}});

    Optimization::ConstantPropagation(block);

    REQUIRE(block.back().GetArg(0).IsImmediate());
    REQUIRE(block.back().GetArg(0).GetU64() == static_cast<u64>(std::numeric_limits<s64>::min()));
}

TEST_CASE("exclusive monitor: mixed sizes do not reuse stale bytes", "[exclusive]") {
    ExclusiveMonitor monitor{1};

    monitor.ReadAndMark<u32>(0, 0x1000, [] { return u32{0xAABBCCDD}; });
    monitor.ReadAndMark<u8>(0, 0x1000, [] { return u8{0x11}; });

    bool op_called = false;
    const bool done = monitor.DoExclusiveOperation<u32>(0, 0x1000, [&](u32) {
        op_called = true;
        return true;
    });
    REQUIRE_FALSE(done);
    REQUIRE_FALSE(op_called);

    // A matched pair still succeeds with the exact expected value.
    monitor.ReadAndMark<u32>(0, 0x1000, [] { return u32{0xAABBCCDD}; });
    u32 seen_expected = 0;
    const bool matched = monitor.DoExclusiveOperation<u32>(0, 0x1000, [&](u32 expected) {
        seen_expected = expected;
        return true;
    });
    REQUIRE(matched);
    REQUIRE(seen_expected == 0xAABBCCDD);
}

TEST_CASE("arm: disassembler keeps T-form shifts", "[arm][disassembler]") {
    // ldrt r0, [r1], r2, lsl #2
    REQUIRE(A32::DisassembleArm(0xe6b10102) == "ldrt r0, [r1], +r2, lsl #2");
    // strt r0, [r1], r2, lsl #2
    REQUIRE(A32::DisassembleArm(0xe6a10102) == "strt r0, [r1], +r2, lsl #2");
    // ldrbt r0, [r1], r2, lsl #2
    REQUIRE(A32::DisassembleArm(0xe6f10102) == "ldrbt r0, [r1], +r2, lsl #2");
    // strbt r0, [r1], r2, lsl #2
    REQUIRE(A32::DisassembleArm(0xe6e10102) == "strbt r0, [r1], +r2, lsl #2");
    // pli [r0]
    REQUIRE(A32::DisassembleArm(0xf4d0f000) == "pli [r0, #+0]");
}
