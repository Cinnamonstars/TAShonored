#pragma once
#include <windows.h>

#include <cstdint>

namespace tas {

// Walks the "frame pointer chain". Most of the game's functions start with
// push ebp / mov ebp, esp: then [ebp] holds the caller's ebp and [ebp+4] the return address
// into the caller, so following the saved ebp values climbs the call stack one function at
// a time. `frame` is our own hook's ebp (read it with `__asm mov frame, ebp`; a function with
// inline assembly always gets a standard ebp frame). Every pointer is checked to lie inside
// this thread's stack before it's read, so a function that uses ebp for something else can't
// crash us; we just stop there (0) or get an address from further up.
template <size_t N>
void WalkStack(uintptr_t frame, uintptr_t (&stack)[N]) {
    auto* tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());  // the thread's info block: stack range
    uintptr_t low = reinterpret_cast<uintptr_t>(tib->StackLimit);
    uintptr_t high = reinterpret_cast<uintptr_t>(tib->StackBase);
    for (uintptr_t& out : stack) out = 0;
    for (uintptr_t& out : stack) {
        if (frame < low || frame + 8 > high) return;
        const auto* f = reinterpret_cast<const uintptr_t*>(frame);
        out = f[1];
        uintptr_t next = f[0];
        if (next <= frame) return;  // callers' frames are always higher up the stack
        frame = next;
    }
}

}  // namespace tas
