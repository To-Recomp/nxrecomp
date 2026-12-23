# C++ exceptions in translated code

Titles built with the Nintendo SDK throw C++ exceptions (Unity/IL2CPP uses them for managed exceptions). The guest's own libunwind runs
unchanged: `__cxa_throw` -> `_Unwind_RaiseException` walks the guest stack with `.eh_frame`, calls the personality routine (translated code like
any other) and ends by restoring the registers of the target frame and branching (`br`) to a **landing pad**: an address in the middle of a function,
reached by no direct branch. A static translation has three problems with that, solved as follows.

* **The pad is not code the analysis would find.** `src/eh.cpp` reads the `.eh_frame_hdr` named by the MOD0 header of every module (and NRO), walks its
  FDEs and their LSDA call-site tables. Every FDE start becomes a function entry (origin `eh-frame`), and every landing pad is seeded as code of the
  function with that FDE (`Function::pads`). `nx-gen` prints `exception tables: ... landing pads in generated functions, ... pads outside any function`.
* **The branch leaves the host call stack.** The generated functions are host functions that mirror the guest frames. `nxrt_dispatch` (the indirect
  branch hook) turns a branch to translated code that is not a function entry into a host exception, `nxrt::LandingPad{target, lr}`; the callee frames
  unwind (destructors of run-time objects run), exactly as the guest unwinder discarded those guest frames.
* **A frame must resume in the middle of its body.** A function that owns pads is emitted as
  `try { switch (eh_pad) { case <pad>: goto L_<pad>; ... } body } catch (const LandingPad&) { ... goto again; }`. The handler takes the exception when
  the target is one of its pads **and** the restored guest `sp` is not above the `sp` the function was entered with (the pad's frame is this activation,
  not a recursive callee's: those have a lower entry `sp`); otherwise it rethrows. The guest registers are already those of the pad.

An exception nobody owns ends the thread with a message naming the target, `lr` and `sp` (`Process::thread_main`). Functions without pads are
generated exactly as before (no cost on the normal path).

Test: `eh_test` runs real generated code of a hand-built module (`tests/eh_fixture.hpp`) with tables, a pass-through frame that owns another pad, and
a branch to an address that is no pad.
