# minicoro

`minicoro.h` of minicoro v0.2.0 (https://github.com/edubart/minicoro, commit `02dad0f`), unmodified, with its `LICENSE`
(Unlicense or MIT-0). The PSP runtime runs every guest thread on one of its coroutines (`fiber.cpp`): an assembly
context switch on Linux and Windows x86-64, and stacks the OS commits only as they are used.
