# Extended debug port

This fork extends mGBA's emulator-side debug port — the block of fake I/O
registers that homebrew can use to talk to the emulator. Upstream mGBA
provides logging through this port; this fork grows it into a wider channel
for automated testing, profiling and debugging tooling.

## Background: the upstream debug port

| Address     | Register         | Behavior |
|-------------|------------------|----------|
| `0x4FFF600` | `DEBUG_STRING`   | 256-byte buffer for log text (upstream) |
| `0x4FFF700` | `DEBUG_FLAGS`    | write log level + send bit to flush the string (upstream) |
| `0x4FFF780` | `DEBUG_ENABLE`   | write `0xC0DE` to enable the port; reads `0x1DEA` while enabled (upstream) |

The port must be enabled with the `0xC0DE` handshake before anything else
responds. While disabled, every register in this page behaves exactly like
any other unused I/O address.

## Extension: identification registers

| Address     | Register           | Behavior |
|-------------|--------------------|----------|
| `0x4FFF7FC` | `DEBUG_VERSION`    | reads `0x0001` — extended-port revision |
| `0x4FFF7FE` | `DEBUG_ID`         | reads `0x1DEB` — extended-port magic |

The `0xC0DE`/`0x1DEA` handshake only proves that *some* mGBA-style debug
port is present — upstream mGBA answers it, and so do other emulators
that adopted the logging convention. None of them implement the extended
registers, where reads would return open-bus garbage. Clients must
therefore probe for the extension explicitly: a single 32-bit read at
`0x4FFF7FC` equals `0x1DEB0001` only on this fork (a 32-bit known
constant makes an accidental open-bus match negligible). The version half
gates future revisions without further probes.

## Extension: cycle counter registers

| Address     | Register           | Behavior |
|-------------|--------------------|----------|
| `0x4FFF800` | `DEBUG_CYCLES_LO`  | bits 0–15 of the cycle count; **reading it latches all 64 bits** |
| `0x4FFF802` | `DEBUG_CYCLES_ML`  | bits 16–31 of the latched value |
| `0x4FFF804` | `DEBUG_CYCLES_MH`  | bits 32–47 of the latched value |
| `0x4FFF806` | `DEBUG_CYCLES_HI`  | bits 48–63 of the latched value |

Semantics:

- The value is the emulator's global cycle count on the CPU master clock
  (2^24 ≈ 16.78 MHz), monotonically increasing from power-on. It is exact at
  the moment of the read, including cycles of the currently executing
  instruction block.
- Reading `DEBUG_CYCLES_LO` snapshots the full 64-bit count into an internal
  latch; the other three halfwords return latch contents. Read `LO` first,
  then the higher halfwords, and the combined value can never tear against
  the running clock. A 32-bit `ldr` from `0x4FFF800` therefore returns a
  coherent low word in one instruction.
- All four registers are read-only and respond **only while the debug port
  is enabled**. Disabled, they read as open bus, exactly like unpatched mGBA
  and real hardware.

## Extension: assert register

| Address     | Register        | Behavior |
|-------------|-----------------|----------|
| `0x4FFF808` | `DEBUG_ASSERT`  | write-only; writing any 16-bit code while the port is enabled records a failed assertion (code + exact cycle) |

Software writes an assertion code here when an internal invariant breaks.
The emulator latches the code and the cycle count of the write; the batch
runner (see `batch.md`) then stops the run at the next frame boundary and
exits with code 2, reporting `BATCH_ASSERT code=N frame=N cycle=N`. Writes
while the port is disabled are ignored (logged as unused-I/O, like before);
on real hardware the write is inert. Cycle stamps are exact for writes made
by running software; writes injected from script context between frames
carry the frame boundary's timing instead.

## Behavior on real hardware

This page of addresses is unused I/O space on a real GBA: writes are
ignored and reads return open-bus garbage. The `DEBUG_ENABLE` handshake is
what makes the scheme safe — on hardware the readback never returns
`0x1DEA`, so correctly written software detects the port's absence and
skips it. (The page also deliberately avoids the undocumented internal
memory control register at `0x04000800`, which is mirrored at every
address ending in `0x0800` throughout the I/O region.)

Detection and use from C:

```c
#define REG_DEBUG_ENABLE (*(volatile uint16_t*) 0x4FFF780)
#define REG_DEBUG_CYCLES ((volatile uint16_t*) 0x4FFF800)

static bool debug_port_open(void) {
    REG_DEBUG_ENABLE = 0xC0DE;
    if (REG_DEBUG_ENABLE != 0x1DEA) {
        return false; // no mGBA-style debug port at all
    }
    // logging port present; now check for THIS fork's extension
    return *(volatile uint32_t*) 0x4FFF7FC == 0x1DEB0001;
}

static uint64_t debug_cycles(void) {
    uint64_t v = REG_DEBUG_CYCLES[0]; // latches all 64 bits
    v |= (uint64_t) REG_DEBUG_CYCLES[1] << 16;
    v |= (uint64_t) REG_DEBUG_CYCLES[2] << 32;
    v |= (uint64_t) REG_DEBUG_CYCLES[3] << 48;
    return v;
}
```

**In practice, guest code should use only the low 32 bits.** The ARM7TDMI
has no 64-bit multiply or divide (they call out to libgcc helpers), and it
does not need them here: 32 bits wrap every ~256 seconds, and unsigned
wraparound subtraction gives the correct delta across the wrap for any
interval shorter than that — which is every profiling measurement in
practice. Thanks to the latch, one 32-bit `ldr` from `0x4FFF800` is a
coherent, tear-free sample:

```c
static inline uint32_t debug_cycles32(void) {
    return *(volatile uint32_t*) 0x4FFF800; // low read latches; pair is coherent
}
// cost of a code section, correct even across a 32-bit wrap:
uint32_t t0 = debug_cycles32();
/* ... */
uint32_t cost = debug_cycles32() - t0;
```

Typical use: read the counter at two points, subtract, and you have an
exact cycle cost with zero hardware timers consumed and zero measurement
overhead beyond the reads themselves — one GBA video frame is 280,896
cycles, a useful budget yardstick.

The full 64 bits exist for host-side consumers (trace tooling, scripting,
forensics dumps), which want one absolute, never-wrapping timebase across
a whole session. Guest code is never obliged to read the high halfwords.

## Planned extensions

Further registers in this page are planned in the same spirit, all gated
behind the same handshake: an event/trace channel (cycle-stamped event IDs
for structured tracing), profiling begin/end markers with label IDs, and
checkpoint requests. This document is updated as they land.
