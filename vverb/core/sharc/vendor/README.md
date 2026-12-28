# vendor

`asmjit/`: AsmJit 1.21.0 (zlib licence, `asmjit/LICENSE-asmjit.md`: upstream's `LICENSE.md`, which its headers name, renamed), the AArch64 and x86-64 assemblers used by the
SHARC JIT (`sharc_jit.cpp`). Copied unmodified from upstream (core, arm, x86 and support sources and the
top-level headers only; tests and UniCompiler are left out). The files match upstream commit
`0bd5787b54b575ed94bf32ac452153b34385c514`, which `x86/` and `x86.h` were taken from. Built by `vverb/CMakeLists.txt` with
`ASMJIT_STATIC ASMJIT_NO_COMPILER ASMJIT_NO_BUILDER` and the target's own backend only (`ASMJIT_NO_X86` or `ASMJIT_NO_AARCH64`).
