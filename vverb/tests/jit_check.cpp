// jit_check: the SHARC translator (core/sharc/sharc_jit.cpp) against the interpreter on random
// programs, bit for bit. No firmware needed: the words are random, kept when they decode to one of
// the forms the translator emits itself (computes with data moves, register moves, MODIFY), inside a
// counter loop. Registers start as normal numbers, zeros, denormals, infinities, NaNs and overflow and
// underflow bait; addresses are in internal memory, circular buffers and straight, with block ends
// among them; a program that stops with an error must stop with the same error at the same place.
// check_machine 3 makes the same comparison on the firmware.
#include "../core/sharc/sharc.hpp"
#include "../core/sharc/sharc_jit.hpp"
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <string>

#ifndef SH_JIT
int main()
{
    std::printf("jit_check: this build has no translator\n");
    return 0;
}
#else
using namespace sh;

namespace {
struct NoBus : Bus {
    uint32_t iop_read(uint32_t) override { return 0x12345678u; }
    void iop_write(uint32_t, uint32_t) override {}
    uint32_t* ext_word(uint32_t) override { return nullptr; }
};
constexpr uint32_t START = 0x40100, BODY = 40;

std::string differs(Core& a, Core& b)
{
    if (a.steps != b.steps) return "steps " + std::to_string(a.steps) + " / " + std::to_string(b.steps);
    for (int k = 0; k < 32; ++k)
        if (a.RR[k] != b.RR[k]) return std::string(k & 1 ? "S" : "R") + std::to_string(k / 2) + " " + hx(a.RR[k]) + " / " + hx(b.RR[k]);
    for (int k = 0; k < 16; ++k)
        if (a.I[k] != b.I[k]) return "I" + std::to_string(k) + " " + hx(a.I[k]) + " / " + hx(b.I[k]);
    if (a.X.astat != b.X.astat || a.Y.astat != b.Y.astat) return "ASTAT " + hx(a.X.astat) + " " + hx(a.Y.astat) + " / " + hx(b.X.astat) + " " + hx(b.Y.astat);
    if (a.X.stky != b.X.stky || a.Y.stky != b.Y.stky) return "STKY";
    if (!(a.X.mrf == b.X.mrf) || !(a.Y.mrf == b.Y.mrf) || !(a.X.mrb == b.X.mrb) || !(a.Y.mrb == b.Y.mrb)) return "MR";
    if (a.nloops != b.nloops || a.pcsp != b.pcsp || a.next_pc() != b.next_pc()) return "sequencer";   // (cur_pc is written only for the code that reads it)
    if (a.seg_pc != b.seg_pc || a.seg_steps != b.seg_steps) return "segment start";
    if (std::memcmp(a.mem[0], b.mem[0], BLK_WORDS * 4) || std::memcmp(a.mem[1], b.mem[1], BLK_WORDS * 4)) return "memory";
    return "";
}
}  // namespace

int main(int argc, char** argv)
{
    const int programs = argc > 1 ? std::atoi(argv[1]) : 1500;
    std::mt19937_64 rng(2496);
    auto u32 = [&] { return (uint32_t)rng(); };
    auto value = [&]() -> uint32_t {
        uint32_t s = u32() & 0x80000000u, m = u32() & 0x7FFFFFu;
        switch (u32() % 16) {
        case 0: return s;                                   // zero
        case 1: return s | m;                               // denormal
        case 2: return s | 0x7F800000u;                     // infinity
        case 3: return s | 0x7F800000u | m | 1;             // NaN
        case 4: return s | 0x7F000000u | m;                 // overflow bait
        case 5: return s | 0x00800000u | m;                 // underflow bait
        case 6: return u32();                               // an integer
        case 7: return s | 0x3F800000u;                     // one: cancellation
        default: return s | (0x3C000000u + ((u32() % 8) << 23)) | m;
        }
    };
    uint64_t native = 0, total = 0;
    int bad = 0, kinds[8] = {}, errors = 0;
    NoBus bus;
    for (int n = 0; n < programs && bad < 10; ++n) {
        auto A = std::make_unique<Core>(), B = std::make_unique<Core>();
        if (A->jit->refused()) {
            std::printf("jit_check: this processor or system does not allow the translator; nothing to compare\n");
            return 0;
        }
        const bool simd = n & 1;
        const uint32_t mode = RND32 | TRUNC | CBUFEN | (simd ? PEYEN : 0) | (n % 5 == 4 ? BDCST1 | BDCST9 : 0);
        std::vector<uint64_t> words;
        words.push_back((uint64_t)0x0C << 40 | (uint64_t)(2 + u32() % 6) << 24 | BODY);   // LCNTR = 2..7, DO to the last word UNTIL LCE
        while (words.size() <= BODY) {
            // types 1-4 (top bits 001, 00000001, 010, 011), 5a and 17 (0111, 0000 1111), 19 (0001 0110)
            uint64_t w = rng() & 0xFFFFFFFFFFFFull;
            switch (u32() % 8) {
            case 0: case 1: case 2: w = (w & 0x1FFFFFFFFFFFull) | 1ull << 45; break;
            case 3: w = (w & 0x00FFFFFFFFFFull) | 0x01ull << 40; break;
            case 4: w = (w & 0x1FFFFFFFFFFFull) | 2ull << 45; break;
            case 5: w = (w & 0x0FFFFFFFFFFFull) | 6ull << 44; break;
            case 6: w = (w & 0x0FFFFFFFFFFFull) | 7ull << 44; break;
            default: w = (w & 0x00FFFFFFFFFFull) | (u32() & 1 ? 0x0Full : 0x16ull) << 40; break;
            }
            // half the computes are the float kinds: ALU (unit 00) add / subtract, multiply, multifunction
            if (u32() & 1) {
                uint64_t f = u32() & 0xFFF;
                switch (u32() % 5) {
                case 0: f |= 0x81ull << 12; break;
                case 1: f |= 0x82ull << 12; break;
                case 2: f |= (uint64_t)0x130 << 12; break;
                default: f = (0x18ull + (u32() & 1)) << 16 | (1ull << 22) | (u32() & 0xFFFF); break;
                }
                w = (w & ~0x7FFFFFull) | f;
            }
            Op op{};
            decode(op, w, START + (uint32_t)words.size(), mode & MODE1_KEY);
            Shape sh;
            const int simple = op_simple(op);
            const bool shape = op_shape(op, sh);
            if (op_is_err(op) || (!simple && !shape)) continue;
            if (simple == SIMPLE_MODIFY && (op.imm + 64u) > 128u) continue;   // keep addresses near
            if ((simple == SIMPLE_T5 || simple == SIMPLE_T5_SIMD) &&
                ((op.ra >= 0x10 && (op.ra < 0x50 || op.ra >= 0x60)) || (op.rb >= 0x10 && (op.rb < 0x50 || op.rb >= 0x60)))) continue;
            if (shape) kinds[sh.kind]++;
            words.push_back(w);
        }
        words.push_back(0);                                   // NOP: the stop point
        for (Core* c : {A.get(), B.get()}) {
            c->bus = &bus;
            c->apply_mode(mode);
            c->mode1 = mode;
            for (size_t k = 0; k < words.size(); ++k) c->set_pm48(START + (uint32_t)k, words[k]);
        }
        B->jit_run = false;
        for (int pass = 0; pass < 12; ++pass) {               // (the first passes decode; then regions are compiled)
            uint32_t mv[16];
            for (int k = 0; k < 32; ++k) A->RR[k] = B->RR[k] = value();
            for (int k = 0; k < 16; ++k) {
                const uint32_t blk = u32() & 1 ? 0x50000u : 0x42000u;
                uint32_t base = blk + 0x100 + u32() % 0x1800, len = u32() & 1 ? 8 + u32() % 64 : 0;
                if (pass % 6 == 5 && u32() % 16 == 0) base = blk + (blk == 0x50000u ? 0x3FFC : 0x1FFC), len = 0;   // the block's last words
                mv[k] = (uint32_t)((int)(u32() % 9) - 4);
                for (Core* c : {A.get(), B.get()}) c->I[k] = base + (len ? 3 : 0), c->M[k] = mv[k], c->L[k] = len, c->B[k] = base;
            }
            for (int k = 0; k < 0x400; ++k) {
                const uint32_t at = u32() % 0x1A00, v = value();
                A->mem[1][at] = B->mem[1][at] = v;
                A->mem[0][0x2000 + at] = B->mem[0][0x2000 + at] = v;
            }
            std::string err[2];
            const uint64_t i0 = A->jit->insns, s0 = A->steps;
            int e = 0;
            for (Core* c : {A.get(), B.get()}) {
                c->nloops = c->pcsp = 0;
                c->X.astat = c->Y.astat = pass * 0x01010101u;
                c->set_pc(START);
                c->stop_at = START + BODY + 1;
                try { c->run(2000); } catch (std::exception& x) { err[e] = x.what(); }
                ++e;
            }
            native += A->jit->insns - i0;
            total += A->steps - s0;
            // (after an error the core is not used again: the translator counts the failing instruction, the interpreter does not)
            std::string d = err[0] != err[1] ? "error \"" + err[0] + "\" / \"" + err[1] + "\"" : err[0].empty() ? differs(*A, *B) : "";
            if (!d.empty()) {
                std::printf("  FAIL program %d pass %d (%s): translated / interpreted: %s\n", n, pass, simd ? "SIMD" : "SISD", d.c_str());
                ++bad;
                break;
            }
            if (!err[0].empty()) { ++errors; if (argc > 2) std::printf("%s\n", err[0].c_str()); break; }          // both stopped alike: the cores are not reused
        }
    }
    std::printf("jit_check: %d programs, %llu instructions, %llu translated; %d stopped with the same error; computes: %d float multifunction, "
                "%d add / subtract, %d multiply, %d others; %d mismatches\n",
                programs, (unsigned long long)total, (unsigned long long)native, errors, kinds[K_MF] + kinds[K_MFS], kinds[K_FADD] + kinds[K_FSUB],
                kinds[K_FMUL], kinds[K_GEN], bad);
    if (native * 4 < total) { std::printf("  FAIL too little was translated for this to check anything\n"); return 1; }
    return bad ? 1 : 0;
}
#endif
