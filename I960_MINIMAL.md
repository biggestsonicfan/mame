# i960_minimal

MAME cut down to the Intel 80960 core, the debugger and the emulator core
they need: one machine, `i960ls`, the lockstep follower (branch
`i960-lockstep`, `src/devices/cpu/i960/i960ls.h`). It has no bus: its i960
takes every read from a full MAME running a game and checks every write,
register and cycle count against it, through a shared-memory file.

    make SUBTARGET=i960min SOURCES=src/mame/intel/i960ls.cpp REGENIE=1 -j2

    MAME_I960_LOCKSTEP=leader:/dev/shm/i960ls   mame sfight -video none ...
    MAME_I960_LOCKSTEP=follower:/dev/shm/i960ls i960min i960ls -video none

Add `-debug` (imgui or `-debugger gdbstub`) on the follower to stop at the
first difference.

What went: every driver but `intel/i960ls.cpp`; every CPU, sound, video,
machine, bus and format source the build doesn't compile; netlist; tools,
tests and benchmarks; hash, docs, artwork, samples, languages, plugins but
gdbstub and console. Made by stripping a tree of the fork's `shared` branch
with the object files of that SOURCES build as the list of what stays.
