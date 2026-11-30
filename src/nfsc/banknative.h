#ifndef NFSC_BANKNATIVE_H_
#define NFSC_BANKNATIVE_H_

// Audio bank routines translated at build time (tools/recompiler/bankcode.py, generated/nfsc_bank.cpp; from NFSUG2_VITA, MIT) and the
// pieces they run with (bankcode.cpp). A translation does what the bank code interpreter does, step for step:
// the same loads and stores in the same order, registers and flags in cpu at every call and at the return.

#include <cpu.h>
#include <fpu.h>
#include <recomp.h>
#include <x86.h>

#include <climits>
#include <cstdint>
#include <vector>

namespace win32 { class WinApplication; }

namespace nfsc { namespace bankcode {

using x86::reg32;

// The application whose translated library functions the routines call in place (bankcode.cpp install).
extern win32::WinApplication* g_bankApp;

// Stores straight to guest memory. Calls to the audio library run in place (InlineCalls).
// Library calls of Direct runs stay calls (bankcode.py): inlined they made the routines several times larger.
#if defined(__clang__)
#define NFSC_BANK_CALL [[clang::noinline]]
#else
#define NFSC_BANK_CALL
#endif

struct Direct
{
    static constexpr bool InlineCalls = true;
    void st32(reg32 address, reg32 value) { rc::st32(address, value); }
    void st8(reg32 address, x86::reg8 value) { rc::st8(address, value); }
};

// Stores to guest memory, each logged with the value it replaced.
struct Recording
{
    static constexpr bool InlineCalls = false;
    struct Store
    {
        reg32   address;
        reg32   value;
        reg32   previous;
        uint8_t size;
    };

    std::vector<Store> stores;

    void st32(reg32 address, reg32 value)
    {
        stores.push_back(Store{ address, value, rc::ld32(address), 4 });
        rc::st32(address, value);
    }

    void st8(reg32 address, x86::reg8 value)
    {
        stores.push_back(Store{ address, value, rc::ld8(address), 1 });
        rc::st8(address, value);
    }

    // Puts the replaced values back, last store first; the log is kept.
    void undo()
    {
        for (auto it = stores.rbegin(); it != stores.rend(); ++it)
        {
            if (it->size == 4)
                rc::st32(it->address, it->previous);
            else
                rc::st8(it->address, x86::reg8(it->previous));
        }
    }
};

// Operands and result of the last add or cmp; cf, of, zf and sf go to cpu.flags when something reads them.
struct LazyFlags
{
    enum Kind : uint8_t
    {
        None,
        Add,
        Sub,
    };

    uint8_t kind = None;
    reg32   a = 0;
    reg32   b = 0;
    reg32   r = 0;

    reg32 add(reg32 x, reg32 y)
    {
        kind = Add;
        a = x;
        b = y;
        r = x + y;
        return r;
    }

    reg32 sub(reg32 x, reg32 y)
    {
        kind = Sub;
        a = x;
        b = y;
        r = x - y;
        return r;
    }

    inline bool isLess(const x86::CPU& cpu) const
    {
        if (kind == Sub)
            return x86::sreg32(a) < x86::sreg32(b);
        if (kind == Add)
            return (int64_t(x86::sreg32(a)) + int64_t(x86::sreg32(b))) < 0;
        return cpu.flags.sf != cpu.flags.of;
    }

    inline bool isGreater(const x86::CPU& cpu) const
    {
        if (kind == Sub)
            return x86::sreg32(a) > x86::sreg32(b);
        if (kind == Add)
            return (int64_t(x86::sreg32(a)) + int64_t(x86::sreg32(b))) > 0;
        return cpu.flags.sf == cpu.flags.of && !cpu.flags.zf;
    }

    void materialize(x86::CPU& cpu)
    {
        if (kind == None)
            return;
        if (kind == Add)
        {
            cpu.flags.cf = r < a;
            cpu.flags.of = ((a ^ r) & (b ^ r)) >> 31;
        }
        else
        {
            cpu.flags.cf = a < b;
            cpu.flags.of = ((a ^ b) & (a ^ r)) >> 31;
        }
        cpu.flags.zf = r == 0;
        cpu.flags.sf = r >> 31;
        kind = None;
    }
};

// Registers into cpu and the pending flags into cpu.flags.
inline void storeState(x86::CPU& cpu, LazyFlags& flags, reg32 eax, reg32 ecx, reg32 edx, reg32 ebx, reg32 esp,
                       reg32 ebp, reg32 esi, reg32 edi)
{
    cpu.eax = eax;
    cpu.ecx = ecx;
    cpu.edx = edx;
    cpu.ebx = ebx;
    cpu.esp = esp;
    cpu.ebp = ebp;
    cpu.esi = esi;
    cpu.edi = edi;
    flags.materialize(cpu);
}

// Inline native equivalents of the hottest pure EA bank library helpers (~83% of all bank call sites).
inline reg32 bank_898423(reg32 p)
{
    const double prod = double(int32_t(rc::ld32(p + 8u))) * double(int32_t(rc::ld32(p + 4u))) * double(rc::ldf32(p));
    return reg32(x86::fistInteger<x86::sreg32>(double(float(prod))));
}

inline reg32 bank_89869f(reg32 p)
{
    const int32_t d = int32_t(rc::ld32(p + 4u) - rc::ld32(p + 8u));
    const int32_t m = int32_t(rc::ld32(p));
    return reg32(d < m ? m : d);
}

inline reg32 bank_89832d(reg32 p)
{
    const int32_t idx = int32_t(rc::ld32(p + 4u));
    return (idx > 0 && idx <= int32_t(rc::ld8(p))) ? rc::ld32(p + reg32(idx) * 4u + 4u) : 0u;
}

inline reg32 bank_898675(reg32 p)
{
    uint32_t sum = rc::ld32(p + 8u);
    const uint32_t count = rc::ld8(p);
    for (uint32_t i = 1; i < count; ++i)
        sum += rc::ld32(p + 8u + i * 4u);
    const int32_t cap = int32_t(rc::ld32(p + 4u));
    return reg32(int32_t(sum) > cap ? cap : int32_t(sum));
}

inline reg32 bank_898487(reg32 p)
{
    const int32_t d = int32_t(rc::ld32(p + 4u));
    if (!d)
        return 0u;
    const int32_t n = int32_t(rc::ld32(p));
    return (n == INT32_MIN && d == -1) ? reg32(INT32_MIN) : reg32(n / d);
}

inline reg32 bank_898090(reg32 p)
{
    const uint32_t count = rc::ld8(p);
    for (uint32_t i = 0; i < count; ++i)
        if (rc::ld32(p + 4u + i * 4u) != 0)
            return 1u;
    return 0u;
}

inline reg32 bank_898440(reg32 p)
{
    uint32_t sum = rc::ld32(p + 4u);
    const uint32_t count = rc::ld8(p);
    for (uint32_t i = 1; i < count; ++i)
        sum += rc::ld32(p + 4u + i * 4u);
    return sum;
}

inline reg32 bank_89849f(reg32 p)
{
    const int32_t d = int32_t(rc::ld32(p + 4u));
    if (!d)
        return 0u;
    const int32_t n = int32_t(rc::ld32(p));
    return (n == INT32_MIN && d == -1) ? 0u : reg32(n % d);
}

inline reg32 bank_8986b5(reg32 p)
{
    const int32_t prod = int32_t(rc::ld32(p + 8u) * rc::ld32(p + 4u));
    const int32_t cap = int32_t(rc::ld32(p));
    return reg32(prod > cap ? cap : prod);
}

// Logs what the bank code at ip does that is not run and traps.
[[noreturn]] void unsupported(reg32 ip, const char* what);

// Resume point result of a routine that returned.
const uint32_t Returned = 0xffffffffu;

// Runs a translated routine from a resume point (0: its first instruction, k: the instruction after its k-th call)
// to its next call, with the registers and flags in cpu and cpu.ip the call target, and returns the resume point
// after that call; or to its return, with the registers and flags in cpu, and returns Returned. begin is the
// routine's address, bank the address of the bank that holds it.
template <typename Memory>
using Run = uint32_t (*)(x86::CPU& cpu, Memory& memory, reg32 begin, reg32 bank, uint32_t resume);

enum RelocationKind : uint8_t
{
    CallTarget,     // rel32 of a call to value: value - (begin + offset + 4)
    BankOffset,     // dword value + bank
};

// A dword the bank loader changes, at offset from the routine's start.
struct Relocation
{
    uint32_t offset;
    uint8_t  kind;
    reg32    value;
};

// Routine bytes the translation was made from: [offset, offset + length) from the routine's start.
struct Span
{
    uint32_t offset;
    uint32_t length;
};

struct Translation
{
    const char*         name;
    uint32_t            length;         // routine bytes: entry +0x2C - entry +0x28
    const uint8_t*      bytes;          // file bytes from the routine's start, byteCount of them
    uint32_t            byteCount;
    const Span*         spans;          // the instructions it runs
    uint32_t            spanCount;
    const Relocation*   relocations;    // inside the spans
    uint32_t            relocationCount;
    const uint32_t*     resumeOffsets;  // offset of the instruction at each resume point
    uint32_t            resumeCount;
    Run<Direct>         run;
    Run<Recording>      record;
};

extern const Translation* const g_translations;
extern const uint32_t g_translationCount;

}}

#endif /* !NFSC_BANKNATIVE_H_ */
