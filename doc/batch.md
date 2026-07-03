# mgba-batch — headless scenario runner

`mgba-batch` runs a ROM for a bounded number of frames with no window, no
audio and no user configuration, optionally driven by a Lua script. It is
built for automated testing: one-shot invocations, machine-readable results,
deterministic runs. Built when `BUILD_BATCH` is enabled (default on, requires
Lua scripting support).

## Usage

    mgba-batch [-F FRAMES] [-L script.lua] [-A artifacts-dir] rom.gba

- `-F FRAMES` — frame budget (default 3600). The run always terminates.
- `-L FILE` — Lua scenario to load before the run starts.
- `-A DIR` — artifacts directory (created if missing); receives `run.json`
  and anything the script writes there.
- The standard mGBA options also apply (`-b` BIOS, `-t` savestate,
  `-C option=value` config overrides, `-l` log level).

## Exit protocol

| Code | Meaning |
|------|---------|
| 0    | script set `BATCH_EXIT = 0` (pass) — or no script was given and the budget elapsed |
| 2    | the guest wrote the debug assert register (`debug-port.md`); a `BATCH_ASSERT code=N frame=N cycle=N` line reports the details. Reserve 2 for this — don't use it as a `BATCH_EXIT` value |
| 1–123| script set `BATCH_EXIT` to that value (scenario failure codes) |
| 124  | a script was given but never set `BATCH_EXIT` within the budget (timeout) |
| 125  | infrastructure error: bad ROM, script load/run failure |

A `BATCH_RESULT frames=RUN/BUDGET exit=CODE` line is printed at the end of
every completed run, and `run.json` in the artifacts directory records the
ROM path, script, frame counts and exit code.

## Script environment

Scripts see the same `emu`, `console` and `callbacks` API as mGBA's GUI
scripting console (documented at
[mgba.io/docs/scripting.html](https://mgba.io/docs/scripting.html)), plus:

- `BATCH_FRAMES` — the frame budget.
- `BATCH_ARTIFACTS` — the artifacts directory path (only when `-A` given);
  the natural target for `emu:screenshot(...)` output.
- `BATCH_EXIT` — set this global to a number to end the run; it becomes the
  process exit code.

The `"frame"` callback fires after every emulated frame, from the batch loop
itself — there is no free-running thread, so runs are lockstep-deterministic:
the same ROM, script and inputs produce identical results every time (frame
timing is exact to the cycle). The `"start"`, `"reset"` and `"shutdown"`
callbacks fire at the corresponding points of the run. The full Lua standard
library is available (including `io` for writing artifact files; close files
in a `"shutdown"` callback).

Minimal scenario:

```lua
local checks = 0
callbacks:add("frame", function()
    checks = checks + 1
    if checks == 60 then
        if BATCH_ARTIFACTS then
            emu:screenshot(BATCH_ARTIFACTS .. "/second-one.png")
        end
        BATCH_EXIT = 0
    end
end)
```

## Determinism notes

- The user's mGBA configuration file is deliberately NOT loaded; only
  command-line options affect the run.
- Idle-loop optimization is enabled and log level defaults to
  INFO-and-above; override either with `-C`.
- Combined with the debug port extensions (see `debug-port.md`), scripts can
  assert on exact cycle counts across frames.
