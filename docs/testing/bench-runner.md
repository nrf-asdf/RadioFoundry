<!-- SPDX-License-Identifier: MIT -->

# The bench runner: operator-paced tests in the firmware

A bench build that turns the radio into its own test fixture. The test is a table of steps compiled into the
firmware. The radio shows each step, the person at the radio keys and listens, and the radio records what happened.
It found the AT-D878UVII Plus's microphone enable and its FM transmit path (bring-up sessions 54 and 55), after
timed, self-stepping hunts had not. Written for that radio (`boards/d878uv/bench_d878uv.c`, its logic in
`boards/d878uv/bench_steps.h`); the method suits any radio with a screen, two spare keys and a debug link.

## 1. Why it works

| Problem at the bench | What the runner does |
|---|---|
| The USB cable in the accessory jack switches the speaker **and the internal microphone** out | The operator works with the cable out. The radio keeps every result until it is plugged back in |
| One person, many settings | The screen shows the step number, what it sets and what to do. The operator sets the pace, not a timer |
| "Which key was that?" | The radio logs each key with its step and time, so outside measurements line up afterwards |
| A tester's memory | The key below PTT marks "heard it" on the step. Marks are read back, not remembered |
| Hidden state | Each step says exactly what it changes. Everything else stays as the normal firmware has it |

## 2. Using it

### Build, install, start

```
make BOARD=d878uv "D878UV_DEFS=-DD878UV_BENCH_STEPS=1 -DD878UV_TX_BENCH=1 -DD878UV_BENCH_TXPATH=1" BUILD=build/t-bench -j8
python3 stub/stubtool.py PORT --board d878uv --rfoundry-enter --write-app build/t-bench/rfoundry_d878uv.bin --boot reset
python3 tools/rfoundry_debug.py radio set tot_s 2   # before tuning: the time-out ends bench keys with a terminator
python3 tools/rfoundry_debug.py radio mode fm       # then the channel: mode, freq, cc, ts, target
python3 tools/rfoundry_debug.py reg 9 0 512         # the PA drive (capped by txguard.h)
python3 tools/rfoundry_debug.py reg 7 0 1           # start the runner
```

Normal builds transmit. `D878UV_TX_BENCH` adds the bench's limits and tools (`txguard.h`): every key ends after 3 s,
the PA drive is capped at the calibration's Low unless `D878UV_TX_FULL_POWER=1`, and the debug link sets the drive
(chip 9) and a transmit frequency offset (chip 10). Afterwards restart the radio and put the time-out back: `radio set tot_s 180`, `reg 9 0 0`.

### The operator's side

| Screen | Action |
|---|---|
| BENCH, "press the key above PTT" | That key becomes **next**; the other side key becomes **heard it** |
| The step `n/N`, its name, the instruction | Do what the name says: "- TALK", "- NO TALK". PTT works only on a PTT step |
| The number turns green | The step is marked "heard it" |
| Holding **next** for 1 s | Repeats the step |
| DONE | Plug the USB cable back in |

Tell the operator the whole run before starting: what each step is for, whether the cable stays in or out, and what
to listen for. One clear message, then "go".

### Reading the results

`python3 tools/rfoundry_debug.py diag` shows, after the board's usual lines:

| Line | Meaning |
|---|---|
| `bench step S phase P keys K` | Where the run is |
| `bench marks: 3 7` | The steps marked "heard it" |
| `bench keys: 1@59 1@65 2@75` | Each key as step@uptime-seconds. Compare `t=` at the top of `diag` with the clock to get UTC |
| `levels N: mic A-B tx C-D pa P` | The AT1846S's mic level (0x1A[7:0]) and TX-path level (0x1A[15:8]) while step N transmitted, 0.5 dB units; the PA drive its last key used |
| `trace: …` | The first key's mic level, one reading every 20 ms: speech shows as rises and falls, silence stays flat |

## 3. Writing a run

A run is the `table[]` in `bench_d878uv.c`. Each step:

| Field | Effect |
|---|---|
| `name` | What the operator reads. Say what to do |
| `kind` | `BENCH_PTT` (the operator keys) or `BENCH_LISTEN` (only listens) |
| `dac` | The PA drive from this step on (0: as set) |
| `power` | The power level from this step on, 1 Low to 4 Turbo (0: as set) |
| `codec[]`, `nc` | Codec writes (page, register, value), when the step starts and at each DMR key's start |
| `rf_reg[]`, `rf_val[]`, `nr` | AT1846S writes as each key starts, put back as read when it ends |
| `port`, `pin`, `level` | An MCU line driven for the step, put back after (`port` 0xFF: none) |

Example, the FM check of session 55:

```c
{ .name = "RF TONE - NO TALK", .kind = BENCH_PTT, .dac = 512, .nr = 4,
  .rf_reg = { 0x35, 0x79, 0x3A, 0x41 }, .rf_val = { 10000, 0xD932, 0x10C3, 0x4405 }, .port = 0xFF },
{ .name = "FM VOICE - TALK", .kind = BENCH_PTT, .dac = 512, .port = 0xFF },
{ .name = "FM SILENT - NO TALK", .kind = BENCH_PTT, .dac = 512, .port = 0xFF },
```

Rules that paid off:

- **The owner approves the list first.** Show every step and what it changes before building it.
- **Start with a control** (the normal setting) and, where a signal is in doubt, **a test source**: the RF chip's
  internal tone, a baseband test tone. A tone that arrives proves the path; a voice that doesn't then points at the
  microphone.
- **One change per step.** A run that changes two things at once can't say which one mattered.
- **Talk and silent pairs**, back to back: the silent key gives the noise floor for that setting. Measurements drift
  between runs, so compare only within a pair.
- **Repeat the promising step.** A single good key can be chance: the same setting measured three times spread as
  widely as two different settings did.
- **Settings that might upset the radio go last** (lines tied to the baseband's start-up, a transmit-disabling bit),
  so they can't spoil the rest of the run.
- **Names say what to do**, so nobody has to remember the plan mid-run.

## 4. Measuring

| Instrument | What it gives | Note |
|---|---|---|
| The operator's ear | Heard or not, how it sounds | Mark it on the radio, in the moment |
| A **known-good receiver** | Whether anything reached the air | **Prove the receiver first.** The DM32 never played the AnyTone's FM in about 80 keys, though it plays other FM; an FT-7900 heard it at once |
| The parrot through a hotspot (DMR) | The echo by ear; the hotspot session's per-call decode | Level, clipping, speech-to-gap ratio, energy in 400–700 Hz, a voice-to-hiss band ratio. Give it the radio's key log so calls map to steps |
| A second radio's RSSI sampler | Carrier present, level, squelch | Shows a carrier without audio, which the ear calls "nothing" |
| The AT1846S's own meters | Mic and TX-path level during the key (0x1A) | Recorded by the runner, also with the cable out |
| The baseband's state, read back | WORK_MODE (0x18), VOCODER_SEL (0x10) during a key (chip 5 queries) | PROCESS_MODE and CARRIER_READY can't be read back |

## 5. The debug link's bench chips (AT-D878UVII Plus)

| Chip | Register | Use |
|---|---|---|
| 0 | AT1846S register | Read or write the RF chip |
| 5 | field ID, page = packet type | A baseband field: write, or query its value |
| 6 | page, register | A codec register write through the baseband (write only) |
| 7 | — | Start the runner |
| 8 | ADC channel | An MCU analog input (16 channels; leave a few ms between reads, back-to-back reads reset the radio) |
| 9 | 0 | The bench PA drive (capped at the calibration's Low) |
| 10 | 0, 1 | The DMR modulator gain word; the transmit trim in 10 Hz units |
| 11 | field ID (0xFF all) | The baseband's report log on or off: its lines in the debug link's log |

## 6. Lessons

- The USB cable in the accessory jack mutes the speaker and the internal microphone: any audio test runs with it out.
- Prove the measuring instrument before trusting "nothing".
- An AGC overrides a gain register: switch it off before sweeping that gain.
- Set the time-out before tuning a channel. An install over a running runner ends the run (it gives the screen to the
  stub entry); a debug link screen capture ends it the same way.
- A setting that is "accepted" (acknowledged) isn't proven to work: read state back during the key, or measure.
- A busy frequency (a 433.92 MHz sensor near the bench) makes FM receive tests come and go; pick a quiet one.
