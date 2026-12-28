// sharc_jit_x64.hpp -- the x86-64 emitter of the load-time translator.  Included by sharc_jit.cpp
// (inside its namespaces) in place of the AArch64 one; read that file's head comment first: the
// symbolic sequencer, the exits and what makes the translation exact are the same here, state for
// state.  This file is the same translator written for the other instruction set.
//
// Needs AVX (every x86-64 processor sold for PCs since about 2013); Jit::Jit refuses without it
// and everything is interpreted.  Both calling conventions (System V, Windows x64) are covered: only
// registers that both leave to the callee are kept across calls, and only xmm0-xmm5, which both
// leave to the caller, are used at all.
//
// Registers inside a region:
//   rbx Core, r12 steps, r13 back-edge step limit, r14 internal memory (Core::flat),
//   r15d exit request (a slow path met t_exit), rbp the constants below.
//   Scratch: rax, rcx, rdx, r8-r11, xmm0-xmm5.  [rsp + SAVE..] the values the current
//   instruction stores, read before its compute.
//
// Float.  The interpreter accepts a host result when no operand is Inf/NaN and the result is
// normal, or is zero with a zero operand (sharc_arith.hpp hf_ok).  An add, subtract or multiply
// with an Inf or NaN operand gives Inf or NaN, never a normal number or zero, so the test on the
// result covers the operands.  Denormal operands read as signed zeros: the MXCSR's DAZ bit, which
// Core::run sets with the rounding mode (sharc_core.cpp FpRound), does what hf_ftz does.  The
// common case (every result normal) is inline; a zero result has its own path out of line (Warm),
// and everything else goes to the interpreter's scalar code (Cold).

struct alignas(16) X64Consts {
    uint32_t mag[4], minn[4], rng[4], exp[4];
    uint64_t f_mf[16];                       // by sign bits (mX mY aX aY): MN / AN | AF, X low half, Y high
    uint64_t f_add[4], f_mul[4];
    uint64_t z_add[4];                       // by zero bits: AZ
    X64Consts()
    {
        for (int k = 0; k < 4; ++k) { mag[k] = 0x7FFFFFFFu; minn[k] = 0x00800000u; rng[k] = 0x7F7FFFFFu - 0x00800000u; exp[k] = 0x7F800000u; }
        auto two = [](uint32_t x, uint32_t y) { return (uint64_t)x | (uint64_t)y << 32; };
        for (int k = 0; k < 16; ++k)
            f_mf[k] = two((k & 1 ? MN : 0) | (k & 4 ? AN : 0) | AF, (k & 2 ? MN : 0) | (k & 8 ? AN : 0) | AF);
        for (int k = 0; k < 4; ++k) {
            f_add[k] = two((k & 1 ? AN : 0) | AF, (k & 2 ? AN : 0) | AF);
            f_mul[k] = two(k & 1 ? MN : 0, k & 2 ? MN : 0);
            z_add[k] = two(k & 1 ? AZ : 0, k & 2 ? AZ : 0);
        }
    }
};
const X64Consts& x64_consts() { static const X64Consts c; return c; }

struct Tr {
    Core& c;
    const Off& o;
    Assembler& a;
    CodeHolder& code;
    Region& R;
    Op* ops;
    std::unordered_map<Key, Label, KeyHash> memo;
    std::vector<std::pair<Label, SymState>> work;
    std::unordered_map<Key, Label, KeyHash> stub_st, stub_po;
    std::vector<std::pair<Label, SymState>> stubs_state, stubs_post, stubs_undec;
    Label epilogue;
    Label pending;
    bool has_pending = false;
    size_t nstates = 0, nnative = 0;
    std::vector<int> cover;

    Tr(Core& core, const Off& off, Assembler& as, CodeHolder& ch, Region& r)
        : c(core), o(off), a(as), code(ch), R(r), ops(core.cur_ops) {}

    // ---- registers and the calling convention
#ifdef _WIN32
    const Gp arg0 = rcx, arg1 = rdx, arg2 = r8;
    static constexpr int FRAME = 32 + 16 + 8;            // the callee's home space, the saved values, alignment
    static constexpr int SAVE = 32;
#else
    const Gp arg0 = rdi, arg1 = rsi, arg2 = rdx;
    static constexpr int FRAME = 16 + 8;
    static constexpr int SAVE = 0;
#endif
    Mem m32(int32_t off) const { return dword_ptr(rbx, off); }
    Mem m64(int32_t off) const { return qword_ptr(rbx, off); }
    Mem m8(int32_t off) const { return byte_ptr(rbx, off); }
    Mem saved(int v, bool wide) const { return ptr(rsp, SAVE + 8 * v, wide ? 8 : 4); }
    template <class T> Mem k128(const T& field) const { return xmmword_ptr(rbp, (int32_t)((const char*)&field - (const char*)&x64_consts())); }
    template <class T> Mem ktab(const T& field, const Gp& idx) const
    {
        return qword_ptr(rbp, idx, 3, (int32_t)((const char*)&field - (const char*)&x64_consts()));
    }
    void call(const void* fn) { a.mov(rax, imm((uint64_t)fn)); a.call(rax); }

    // ---- emission helpers
    void flush_pending()
    {
        if (has_pending) { a.jmp(pending); has_pending = false; }
    }
    void jump(const Label& L) { flush_pending(); pending = L; has_pending = true; }
    void bind(const Label& L)
    {
        if (has_pending && pending.id() == L.id()) has_pending = false;
        else flush_pending();
        a.bind(L);
    }
    Label stub_state(const SymState& s)
    {
        Key k = key_of(s);
        auto it = stub_st.find(k);
        if (it != stub_st.end()) return it->second;
        Label L = a.new_label();
        stub_st.emplace(k, L);
        stubs_state.push_back({L, s});
        return L;
    }
    Label stub_post(const SymState& s)
    {
        Key k = key_of(s);
        auto it = stub_po.find(k);
        if (it != stub_po.end()) return it->second;
        Label L = a.new_label();
        stub_po.emplace(k, L);
        stubs_post.push_back({L, s});
        return L;
    }
    void write_state(const SymState& s)
    {
        for (int k = 0; k < s.qn; ++k) {
            a.mov(m32(o.q + 4 * k), s.q[k].pc);
            a.mov(m8(o.qseg + k), s.q[k].seg);
        }
        a.mov(m32(o.qn), s.qn);
        a.mov(m32(o.fetch_pc), s.fpc);
        a.mov(m8(o.redirect), s.rdr);
        a.mov(m64(o.steps), r12);
    }

    // ---- control flow between symbolic states (qn == 2)
    void goto_state(const SymState& s)
    {
        Key k = key_of(s);
        auto it = memo.find(k);
        if (it != memo.end()) {
            if (code.is_label_bound(it->second)) {          // a back edge: the step-limit check
                flush_pending();
                a.cmp(r12, r13);
                a.ja(stub_state(s));
            }
            jump(it->second);
            return;
        }
        Label L = a.new_label();
        memo.emplace(k, L);
        work.push_back({L, s});
        jump(L);
    }

    // complete the queue (fetch() until two entries), taking loop decisions where a fetch hits
    // the innermost loop's end; then continue at the resulting state
    void fill(SymState s)
    {
        while (s.qn < 2) {
            uint32_t at = s.fpc;
            uint8_t r = s.rdr;
            if (s.nl && at == s.end[s.nl - 1]) {
                int li = s.nl - 1;
                flush_pending();
                Label bail = stub_state(s);             // fetch not done yet: run_ does it
                Label lexit = a.new_label();
                a.mov(eax, m32(o.pcsp));
                a.test(eax, eax);
                a.jz(bail);
                a.cmp(m32(o.loops + 12 * li + 8), 1);
                a.jz(lexit);
                // back: --count, fetch_pc = PC stack top (must be the loop's top), redirect
                a.mov(ecx, dword_ptr(rbx, rax, 2, o.pcstack - 4));
                a.and_(ecx, MASK24);
                a.cmp(ecx, s.top[li]);
                a.jnz(bail);
                a.dec(m32(o.loops + 12 * li + 8));
                SymState bk = s;
                bk.q[bk.qn++] = {at, r};
                bk.rdr = 1;
                bk.fpc = s.top[li];
                fill(bk);
                // last iteration: pop the loop and the PC stack, fetch_pc = end + 1
                bind(lexit);
                a.dec(eax);
                a.mov(m32(o.nloops), li);
                a.mov(m32(o.pcsp), eax);
                SymState ex = s;
                ex.q[ex.qn++] = {at, r};
                ex.rdr = 0;
                ex.fpc = (s.end[li] + 1) & MASK24;
                ex.nl = li;
                fill(ex);
                return;
            }
            s.q[s.qn++] = {at, r};
            s.rdr = 0;
            s.fpc = (at + 1) & MASK24;
        }
        goto_state(s);
    }

    // ---------------------------------------------------------------- native instructions
    // slow paths out of line.  Cold: the interpreter's own code; kind 0 compute (both PEs / X),
    // 1 ld_pair, 2 st_pair, 3 ld, 4 st (address in eax).  Warm: a float result that is not normal
    // -- zeros accepted here, the rest goes on to the instruction's Cold.
    struct Cold { Label from, back; int kind; const Op* op; uint32_t pc, next; int reg; };
    struct Warm { Label from, back, cold; const Op* op; uint8_t kind; int lanes; };
    std::vector<Cold> colds;
    std::vector<Warm> warms;
    uint32_t cur_p = 0, cur_next = 0;

    int32_t rr(int r, int lane = 0) const { return o.RR + 8 * r + 4 * lane; }
    void cold(int kind, const Op* op, Label from, Label back, int reg = 0)
    {
        colds.push_back({from, back, kind, op, cur_p, cur_next, reg});
    }
    void vload(const Vec& v, int r, int lanes)
    {
        if (lanes == 2) a.vmovq(v, m64(rr(r))); else a.vmovd(v, m32(rr(r)));
    }
    void vstore(const Vec& v, int r, int lanes)
    {
        if (lanes == 2) a.vmovq(m64(rr(r)), v); else a.vmovd(m32(rr(r)), v);
    }
    // ASTAT: (astat & ~clear) | flags (rcx: low half X, high half Y), for one or both PEs
    void astat_merge(int lanes, uint32_t clear)
    {
        a.mov(edx, m32(o.xastat)); a.and_(edx, ~clear); a.or_(edx, ecx); a.mov(m32(o.xastat), edx);
        if (lanes == 1) return;
        a.shr(rcx, 32);
        a.mov(edx, m32(o.yastat)); a.and_(edx, ~clear); a.or_(edx, ecx); a.mov(m32(o.yastat), edx);
    }
    static bool is_mf(uint8_t kind) { return kind == K_MF || kind == K_MFS; }
    // results in xmm4 (and xmm5 for the ALU half of a multifunction), sign bits in eax: write them.
    // zeros: the ALU's zero bits are in r8d (their signs already taken out of eax)
    void float_commit(const Op& op, uint8_t kind, int lanes, bool zeros)
    {
        const X64Consts& K = x64_consts();
        if (is_mf(kind)) {
            vstore(xmm4, op.crm, lanes);
            vstore(xmm5, op.cra, lanes);              // the ALU result wins on crm == cra
            a.mov(rcx, ktab(K.f_mf, rax));
        } else {
            vstore(xmm4, op.crn, lanes);
            a.mov(rcx, kind == K_FMUL ? ktab(K.f_mul, rax) : ktab(K.f_add, rax));
        }
        if (zeros && kind != K_FMUL) a.or_(rcx, ktab(K.z_add, r8));
        astat_merge(lanes, is_mf(kind) ? ALU_FL | MUL_FL : kind == K_FMUL ? MUL_FL : ALU_FL);
    }
    // the bits of a movmskps over the lanes that run
    static int lane_bits(uint8_t kind, int lanes) { return is_mf(kind) ? (lanes == 2 ? 15 : 5) : (lanes == 2 ? 3 : 1); }
    // the inline float kinds (KMF / KFAdd / KFMul)
    void compute_float(const Op& op, uint8_t kind, int lanes)
    {
        const X64Consts& K = x64_consts();
        Warm w{a.new_label(), a.new_label(), a.new_label(), &op, kind, lanes};
        Vec all = xmm4;                              // every result: multiplier low half, ALU high half
        if (is_mf(kind)) {
            vload(xmm0, op.cxm, lanes); vload(xmm1, op.cym, lanes);
            vload(xmm2, op.cxa, lanes); vload(xmm3, op.cya, lanes);
            a.vmulps(xmm4, xmm0, xmm1);
            if (kind == K_MFS) a.vsubps(xmm5, xmm2, xmm3); else a.vaddps(xmm5, xmm2, xmm3);
            a.vmovlhps(xmm0, xmm4, xmm5);            // (the operands are read again by a Warm)
            all = xmm0;
        } else {
            vload(xmm0, op.crx, lanes); vload(xmm1, op.cry, lanes);
            if (kind == K_FMUL) a.vmulps(xmm4, xmm0, xmm1);
            else if (kind == K_FSUB) a.vsubps(xmm4, xmm0, xmm1);
            else a.vaddps(xmm4, xmm0, xmm1);
        }
        // normal and below the largest finite value: |r| - MINN < RNG, unsigned
        a.vpand(xmm1, all, k128(K.mag));
        a.vpsubd(xmm1, xmm1, k128(K.minn));
        a.vpmaxud(xmm2, xmm1, k128(K.rng));
        a.vpcmpeqd(xmm2, xmm2, xmm1);                // not accepted
        a.vmovmskps(ecx, xmm2);
        a.vmovmskps(eax, all);
        a.test(ecx, lane_bits(kind, lanes));
        a.jnz(w.from);
        if (lanes == 1) a.and_(eax, lane_bits(kind, 1));
        float_commit(op, kind, lanes, false);
        a.bind(w.back);
        cold(0, &op, w.cold, w.back, kind | (lanes == 1 ? 0x100 : 0));
        warms.push_back(w);
    }
    // xmm4 / xmm5 results, eax sign bits, ecx the lanes not normal: accept the zeros that have a
    // zero operand (hf_ok), send the rest to the scalar path
    void emit_warm(const Warm& w)
    {
        const X64Consts& K = x64_consts();
        const Op& op = *w.op;
        const int bits = lane_bits(w.kind, w.lanes);
        a.bind(w.from);
        Vec all = xmm4;
        if (is_mf(w.kind)) {
            vload(xmm0, op.cxm, w.lanes); vload(xmm1, op.cym, w.lanes);
            vload(xmm2, op.cxa, w.lanes); vload(xmm3, op.cya, w.lanes);
            a.vmovlhps(xmm0, xmm0, xmm2);
            a.vmovlhps(xmm1, xmm1, xmm3);
            a.vmovlhps(xmm2, xmm4, xmm5);
            all = xmm2;
        } else {
            vload(xmm0, op.crx, w.lanes); vload(xmm1, op.cry, w.lanes);
        }
        a.vpxor(xmm3, xmm3, xmm3);
        a.vpand(xmm2, all, k128(K.mag));
        a.vpcmpeqd(xmm2, xmm2, xmm3);                // the result is zero
        a.vmovmskps(r8d, xmm2);
        a.vpand(xmm0, xmm0, k128(K.exp));
        a.vpand(xmm1, xmm1, k128(K.exp));
        a.vpcmpeqd(xmm0, xmm0, xmm3);
        a.vpcmpeqd(xmm1, xmm1, xmm3);
        a.vpor(xmm0, xmm0, xmm1);                    // an operand is zero (or denormal)
        a.vmovmskps(r9d, xmm0);
        a.and_(r9d, r8d);
        a.not_(r9d);
        a.and_(r9d, ecx);
        a.test(r9d, bits);                           // neither normal nor such a zero
        a.jnz(w.cold);
        if (w.lanes == 1) a.and_(eax, bits);
        if (is_mf(w.kind)) a.and_(r8d, bits & 12); else a.and_(r8d, bits);
        if (w.kind != K_FMUL) { a.mov(r10d, r8d); a.not_(r10d); a.and_(eax, r10d); }   // a zero sets AZ, not AN
        if (is_mf(w.kind)) a.shr(r8d, 2);
        float_commit(op, w.kind, w.lanes, true);
        a.jmp(w.back);
    }
    // fixed-point ALU ops of alu_fixed (sharc_arith.hpp) emitted inline, one PE
    static bool fixed_inline(int cop)
    {
        switch (cop) {
        case 0x01: case 0x02: case 0x29: case 0x2A: case 0x21: case 0x40: case 0x41: case 0x42: case 0x43:
        case 0x61: case 0x62: return true;
        default: return false;
        }
    }
    void fixed_lane(const Op& op, int lane)
    {
        int cop = op.cop;
        int32_t astat = lane ? o.yastat : o.xastat, stky = lane ? o.ystky : o.xstky;
        Mem x = m32(rr(op.crx, lane)), y = m32(rr(op.cry, lane));
        bool arith = cop == 0x01 || cop == 0x02 || cop == 0x29 || cop == 0x2A;
        bool sub = cop == 0x02 || cop == 0x2A;
        if (arith) { a.xor_(ecx, ecx); a.xor_(edx, edx); }
        a.mov(eax, x);
        switch (cop) {
        case 0x01: a.add(eax, y); break;
        case 0x02: a.sub(eax, y); break;
        case 0x29: a.add(eax, 1); break;
        case 0x2A: a.sub(eax, 1); break;
        case 0x21: break;
        case 0x40: a.and_(eax, y); break;
        case 0x41: a.or_(eax, y); break;
        case 0x42: a.xor_(eax, y); break;
        case 0x43: a.not_(eax); break;
        case 0x61: a.mov(r8d, y); a.cmp(eax, r8d); a.cmovg(eax, r8d); break;
        case 0x62: a.mov(r8d, y); a.cmp(eax, r8d); a.cmovl(eax, r8d); break;
        }
        // flags: AC = carry out (bit 3; a subtraction's is "no borrow"), AV = signed overflow
        // (bit 1, sticky AOS), AZ, AN
        if (arith) { if (sub) a.setnc(cl); else a.setc(cl); a.seto(dl); }
        a.mov(m32(rr(op.crn, lane)), eax);
        a.xor_(r8d, r8d);
        a.test(eax, eax);
        a.setz(r8b);
        a.shr(eax, 31);
        a.lea(r8d, ptr(r8, rax, 2));
        if (arith) { a.lea(r8d, ptr(r8, rdx, 1)); a.lea(r8d, ptr(r8, rcx, 3)); }
        a.mov(eax, m32(astat)); a.and_(eax, ~ALU_FL); a.or_(eax, r8d); a.mov(m32(astat), eax);
        if (arith) { a.shl(edx, 2); a.or_(m32(stky), edx); }          // AOS = 4
    }
    // a compute through its C++ function specialised on the opcode, one PE (the arithmetic
    // functions do not throw)
    void comp_call(const Op& op, int lane)
    {
        a.mov(arg0, rbx);
        a.lea(arg1, ptr(rbx, lane ? o.ype : o.xpe));
        a.mov(arg2, imm((uint64_t)&op));
        call((const void*)comp_special(op));
    }
    // a data register as a universal register code: R (0x00..0x0F) or S (0x50..0x5F); -1 otherwise
    int dreg_loc(int u) const
    {
        if (u < 0x10) return rr(u, 0);
        if (u >= 0x50 && u < 0x60) return rr(u - 0x50, 1);
        return -1;
    }
    // K::run on X (lanes 1) or both PEs (lanes 2), X first
    void compute(const Op& op, uint8_t kind, int lanes)
    {
        if (kind == K_NONE) return;
        if (kind != K_GEN) { compute_float(op, kind, lanes); return; }
        if (!op.comp) return;
        bool fx = comp_is_alu_fixed(op) && fixed_inline(op.cop);
        for (int l = 0; l < lanes; ++l) {
            if (fx) fixed_lane(op, l); else comp_call(op, l);
        }
    }
    // address in eax -> internal word offset in rcx; to slow unless it is internal memory (and,
    // for a pair, a + 1 lies in the same block)
    void word_test(const Label& slow, bool pair)
    {
        a.lea(ecx, ptr(rax, -0x40000));
        a.test(ecx, ~0x13FFFu);
        a.jnz(slow);
        if (!pair) return;
        a.lea(edx, ptr(rcx, 1));
        a.test(edx, 0x3FFF);
        a.jz(slow);
    }
    void load(int reg, bool pair)                // R/S pair reg = ld_pair(eax), or X.R[reg] = ld(eax)
    {
        Label slow = a.new_label(), done = a.new_label();
        word_test(slow, pair);
        if (pair) a.mov(rax, qword_ptr(r14, rcx, 2)); else a.mov(eax, dword_ptr(r14, rcx, 2));
        a.bind(done);
        if (pair) a.mov(m64(rr(reg)), rax); else a.mov(m32(rr(reg)), eax);
        cold(pair ? 1 : 3, nullptr, slow, done);
    }
    void store(int sv, bool pair)                // st_pair(eax, saved value sv), or st
    {
        Label slow = a.new_label(), done = a.new_label();
        word_test(slow, pair);
        a.cmp(pair ? edx : ecx, m32(o.code_hi));
        a.jb(slow);                              // may hold decoded code: the slow path invalidates
        if (pair) { a.mov(rdx, saved(sv, true)); a.mov(qword_ptr(r14, rcx, 2), rdx); }
        else { a.mov(edx, saved(sv, false)); a.mov(dword_ptr(r14, rcx, 2), edx); }
        a.bind(done);
        cold(pair ? 2 : 4, nullptr, slow, done, sv);
    }
    void dag_mod(int i, bool from_m, int m, uint32_t immv, bool cb)   // Core::dag_mod
    {
        a.mov(eax, m32(o.I + 4 * i));
        if (from_m) a.add(eax, m32(o.M + 4 * m)); else a.add(eax, immv);
        if (cb) {                               // L = 0 leaves v unchanged on both sides
            a.mov(ecx, m32(o.L + 4 * i));
            a.mov(edx, m32(o.B + 4 * i));
            a.lea(r9, ptr(rdx, rcx));            // B + L, 64 bits
            a.mov(r8d, eax);
            a.sub(r8d, ecx);                     // v - L
            a.add(ecx, eax);                     // v + L
            a.cmp(eax, edx);
            a.cmovae(ecx, eax);
            a.cmp(rax, r9);
            a.cmovae(ecx, r8d);
            a.mov(m32(o.I + 4 * i), ecx);
        } else a.mov(m32(o.I + 4 * i), eax);
    }
    void bcast(uint16_t mask)                    // S = R; the pair written whole, for the pair loads after it
    {
        while (mask) {
            int r = ctz32(mask);
            a.mov(eax, m32(rr(r)));
            a.mov(rcx, rax);
            a.shl(rcx, 32);
            a.or_(rax, rcx);
            a.mov(m64(rr(r)), rax);
            mask &= mask - 1;
        }
    }
    // a value to store: the pair (SIMD) or the X register, read before the compute
    void save(int sv, int reg, bool simd)
    {
        if (simd) { a.mov(rax, m64(rr(reg))); a.mov(saved(sv, true), rax); }
        else { a.mov(eax, m32(rr(reg))); a.mov(saved(sv, false), eax); }
    }
    void xfer(bool write, bool simd, int sv, int reg)   // address in eax
    {
        if (write) store(sv, simd); else load(reg, simd);
    }
    // the unconditional forms of t1 / t2 / t3d / t4 (sharc_decode.cpp), SIMD through the pair
    // paths, with the same order of effects; and a few simple handlers
    bool native(const Op& op)
    {
#if defined(SH_NO_PAIR) || defined(SH_SOFT_FLOAT) || defined(SH_NO_JIT_NATIVE)
        (void)op;
        return false;
#else
        if (int k = op_simple(op)) {
            if (k == SIMPLE_MODIFY) dag_mod(op.i, false, 0, op.imm, true);
            else if (k == SIMPLE_DREG_IMM) a.mov(m32(rr(op.ra)), op.imm);
            else if (k == SIMPLE_T5 || k == SIMPLE_T5_SIMD) {
                // h_t5 / h_t5_simd with data registers only, unconditional: read the source(s),
                // compute (X, then Y), write the destination(s)
                bool S = k == SIMPLE_T5_SIMD;
                if (op.cond != 31) return false;
                int src = dreg_loc(op.ra), dst = dreg_loc(op.rb);
                int csrc = S && op.i != 0xFF ? dreg_loc(op.i) : src;
                int cdst = S && op.m != 0xFF ? dreg_loc(op.m) : 0;
                if (src < 0 || dst < 0 || csrc < 0 || cdst < 0) return false;
                bool two = S && op.m != 0xFF;
                a.mov(eax, m32(src)); a.mov(saved(0, false), eax);
                if (two) { a.mov(eax, m32(csrc)); a.mov(saved(1, false), eax); }
                compute(op, comp_kind(op), S ? 2 : 1);
                a.mov(eax, saved(0, false)); a.mov(m32(dst), eax);
                if (two) { a.mov(eax, saved(1, false)); a.mov(m32(cdst), eax); }
            }
            return true;
        }
        Shape sh;
        if (!op_shape(op, sh) || sh.cond) return false;
        bool cb = op.x8 & 0x80;                 // F_CBUF
        bool S = sh.simd;
        int lanes = S ? 2 : 1;
        if (sh.type == 1) {
            if (sh.d) save(0, op.ra, S);
            if (sh.p) save(1, op.rb, S);
            compute(op, sh.kind, lanes);
            a.mov(eax, m32(o.I + 4 * op.i));
            xfer(sh.d, S, 0, op.ra);
            a.mov(eax, m32(o.I + 4 * op.i2));
            xfer(sh.p, S, 1, op.rb);
            dag_mod(op.i, true, op.m, 0, cb);
            dag_mod(op.i2, true, op.m2, 0, cb);
            if (!(sh.d && sh.p) && op.bmask) bcast(op.bmask);
            return true;
        }
        if (sh.type == 2) { compute(op, sh.kind, lanes); return true; }
        if (sh.type == 3 || sh.type == 4) {
            bool post = op.x8 & 2;
            if (sh.d) save(0, op.ra, S);
            compute(op, sh.kind, lanes);
            a.mov(eax, m32(o.I + 4 * op.i));
            if (!post) {
                if (sh.type == 3) a.add(eax, m32(o.M + 4 * op.m)); else a.add(eax, op.imm);
            }
            xfer(sh.d, S, 0, op.ra);
            if (post) dag_mod(op.i, sh.type == 3, op.m, op.imm, cb);
            if (!sh.d && op.bmask) bcast(op.bmask);
            return true;
        }
        return false;
#endif
    }
    void emit_colds()
    {
        const JitHelpers& H = jit_helpers();
        for (auto& w : warms) { flush_pending(); emit_warm(w); }
        for (auto& k : colds) {
            bind(k.from);
            a.mov(m32(o.cur_pc), k.pc);
            a.mov(m32(o.q), k.next);
            a.mov(m64(o.steps), r12);
            if (k.kind == 0) {
                a.mov(arg0, rbx);
                a.mov(arg1, imm((uint64_t)k.op));
                call((const void*)((k.reg & 0x100) ? H.compute1[k.reg & 0xFF] : H.compute2[k.reg & 0xFF]));
            } else {
                a.mov(arg1.r32(), eax);
                if (k.kind == 2) a.mov(arg2, saved(k.reg, true));
                else if (k.kind == 4) a.mov(arg2.r32(), saved(k.reg, false));
                a.mov(arg0, rbx);
                call(k.kind == 1 ? (const void*)H.ld_pair : k.kind == 2 ? (const void*)H.st_pair
                     : k.kind == 3 ? (const void*)H.ld : (const void*)H.st);
            }
            a.movzx(ecx, m8(o.t_exit));               // (rax: a load's value)
            a.or_(r15d, ecx);
            a.jmp(k.back);
        }
    }

    // one instruction at a full-queue state
    void emit_state(const SymState& s)
    {
        uint32_t p = s.q[0].pc;
        int idx = Core::op_index(p);
        Op* op = idx >= 0 ? &ops[idx] : nullptr;
        if (!op || op_is_err(*op) || ++nstates > MAX_STATES) { jump(stub_state(s)); return; }
        if (op->h == h_lazy) {                      // not executed yet: leave it to the interpreter
            Label L = a.new_label();
            stubs_undec.push_back({L, s});
            jump(L);
            return;
        }
        cover.push_back(idx);
        if (p < R.lo) R.lo = p;
        if (p > R.hi) R.hi = p;
        if (s.q[0].seg) {                           // run_: a segment starts here
            a.mov(m32(o.seg_pc), p);
            a.mov(m64(o.seg_steps), r12);
        }
        SymState r = s;                                   // the queue as the instruction sees it
        r.q[0] = s.q[1];
        r.qn = 1;
        bool is_do = op_is_do(*op);
        cur_p = p; cur_next = r.q[0].pc;
        const size_t ncold = colds.size();
        if (native(*op)) {
            a.inc(r12);
            if (colds.size() != ncold) {            // only a slow path can ask to leave
                a.test(r15d, r15d);
                a.jnz(stub_post(r));
            }
            ++nnative;
            fill(r);
            return;
        }
        // the handler, with the state it reads (cur_pc, the queue for code_written, steps for errors)
        a.mov(m32(o.cur_pc), p);
        a.mov(m32(o.q), r.q[0].pc);
        a.mov(m64(o.steps), r12);
        a.mov(arg0, rbx);
        a.mov(arg1, imm((uint64_t)op));
        call((const void*)&jit_call);
        a.inc(r12);
        a.movzx(eax, m8(o.t_exit));
        a.or_(eax, m32(o.mpend_n));
        if (!is_do) { a.movzx(ecx, m8(o.br_kind)); a.or_(eax, ecx); }
        else a.test(eax, eax);
        a.jnz(stub_post(r));
        if (is_do) {
            // h_do pushed the loop and the PC stack and asked for a refetch (br_kind 3): the queue
            // restarts at pc + 1 with the new loop innermost
            a.mov(m8(o.br_kind), 0);
            if (s.nl >= 6) { jump(stub_post(r)); return; }   // (h_do stops on overflow first)
            SymState d = r;
            d.qn = 0;
            d.fpc = (p + 1) & MASK24;
            d.end[d.nl] = op->imm & MASK24;
            d.top[d.nl] = (p + 1) & MASK24;
            ++d.nl;
            fill(d);
            return;
        }
        fill(r);
    }

    void run(const SymState& entry)
    {
        epilogue = a.new_label();
        // int fn(Core* c, uint64_t back_edge_limit)
        a.push(rbx); a.push(rbp); a.push(r12); a.push(r13); a.push(r14); a.push(r15);
        a.sub(rsp, FRAME);
        a.mov(rbx, arg0);
        a.mov(r13, arg1);
        a.mov(r12, m64(o.steps));
        a.mov(r14, m64(o.flat));
        a.xor_(r15d, r15d);
        a.mov(rbp, imm((uint64_t)&x64_consts()));
        goto_state(entry);
        while (!work.empty()) {
            auto [L, s] = work.back();
            work.pop_back();
            bind(L);
            emit_state(s);
        }
        flush_pending();
        for (auto& [L, s] : stubs_state) {
            bind(L);
            write_state(s);
            a.mov(eax, JIT_STATE);
            a.jmp(epilogue);
        }
        for (auto& [L, s] : stubs_undec) {
            bind(L);
            a.mov(rax, imm((uint64_t)&R.undecoded));
            a.inc(dword_ptr(rax));
            write_state(s);
            a.mov(eax, JIT_STATE);
            a.jmp(epilogue);
        }
        emit_colds();
        for (auto& [L, s] : stubs_post) {
            bind(L);
            write_state(s);
            a.mov(eax, JIT_POST);
            a.jmp(epilogue);
        }
        bind(epilogue);
        a.add(rsp, FRAME);
        a.pop(r15); a.pop(r14); a.pop(r13); a.pop(r12); a.pop(rbp); a.pop(rbx);
        a.ret();
    }
};
