<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Low latency and the LCD's timing on Goggles N3

How Analog keeps its delay short, why, the limits, and what was measured. One Goggles N3 (`e3t_zv300`, firmware `01.00.0900`),
NTSC cameras, 20 to 24 December 2026, unless a line says otherwise. **Live PAL video was never tested.** The full bench
diary is in the history of this file (pull request 57, commit `8c9f919`).

**There is no Low Latency Mode any more.** What it did for the LCD is now the normal way of working for every steady NTSC picture, with
the picture settings the user chose. `[LIVE]` **This normal way first ran on goggles on 2026-12-25**: six runs of 1 to 4 minutes, started from the
PC over USB, NTSC, one camera, Quad at 10 MHz, and Quad and Dual at 20 MHz. Still open: a session from the menu, a picture that really breaks up, PAL. `[LIVE]` numbers without that
date come from its parts and from the old modes *Standard* and *Ultra*, which a bench file still starts ([below](#for-the-bench)).

Labels as in [ENGINEERING_PLAYBOOK §1](ENGINEERING_PLAYBOOK.md): `[LIVE]` seen on the goggles, `[OFFLINE]` tested on a PC, `[MODEL]`
simulated or calculated, `[ASSUMPTION]` not checked. Unless a line says otherwise, `[LIVE]` here means started from the PC over
USB, with one or two antennas and a strong signal, mostly on F1 (5740 MHz), the first sessions on A1 (5865 MHz). It covers what the
line says, not the whole list of PLAYBOOK §5.2.

Read the numbers with these boundaries in mind:

- Only the camera counts include the whole path from light to light. Every other number ends at the submission to
  `VIDEO0`, at a VSYNC or at a buffer change, and stage times do not add up to a glass-to-glass figure.
- Results of different sessions were not paired. Compare two schedules against the signal's own field clock: the last
  samples of a field arrive in USB packets about 1 ms apart, so the arrival time itself moves by ±0.6 ms.

**Since 2026-12-26 a start draws the rows just ahead of the scan, and the LCD stays at DJI's 60 Hz** ([next section](#rows-ahead-of-the-scan-the-normal-way)).
`[LIVE]` on 2026-12-26, one unit and one NTSC camera: near, at -59 dB, and on a film of a turning camera (ANALOG_RESEARCH §49). A picture that breaks up, the menu, clips and recording are still open. Everything after that section describes the way before it, whole pictures with the LCD
in step, which a bench file `lcd_step` still starts. It goes once the new way has passed on goggles.

## Rows ahead of the scan, the normal way

**Why.** Waiting for whole pictures costs a pilot the most: a field was drawn only when it was complete, and then waited for the next refresh. Putting the LCD
in step with the camera made that wait shorter, but every correction can make the picture jump sideways (["The film before fast_lock"](#the-film-before-fast_lock)),
and how often one is due depends on the camera and the goggles. Here nothing is corrected. The LCD keeps its own time and any camera may slide past it.

**How.** `VIDEO0` reads a surface row by row with the scan ([the film of the scan](#the-film-of-the-scan), `[LIVE]`). So a picture is handed over about 3 ms before a VSYNC with nothing
drawn in it, and each block of 16 rows is drawn when the receiver has decoded it, before the LCD gets there.

- **Which picture** (`n3_scan.h`): at most one new one a refresh, always the oldest newer one. It goes out only if all its rows will be in time, judged by how the fields before it came in
  (`need_us`). Otherwise the last picture is shown for one more refresh.
- **Two clocks:** an NTSC camera is 0.1 % slower than the LCD, so one picture is shown twice about every 17 s. PAL has 50 fields and 60 refreshes: 10 a second are shown twice, as at any 60 Hz.
- **Late rows:** 0.9 ms before the LCD gets to a row that is still not decoded, it is taken from the last complete picture, for that refresh. After that pictures go out with up to 4 ms more reserve,
  which wears off again; a field that breaks off does not count for that. If the drawing itself was held up and the LCD has passed it, it goes on 64 rows ahead of the scan. The rows
  between show an older picture for that refresh. If over 25 % of the pictures have late rows in three reports in a row, whole pictures for 30 s.
- **If `VIDEO0` keeps every surface** for 250 ms, the renderer ends with `VIDEO0 frame recycle timeout`, as with whole pictures, and the launcher brings DJI's picture back.
- **Who draws** (`n3_scan_out.h`): a thread of its own on core 3, one FIFO priority above the main loop. The main loop starts it after a whole picture and stops it for the menu, a clip,
  a message card, a channel search, no signal or a lost VSYNC clock.
- **At a start** whole pictures come first: the VSYNC's clock needs 256 refreshes, about 4.3 s. If the LCD is not at 60 Hz, it stays with whole pictures.
- NTSC fields come in eight strips of 30 lines for this, PAL ones in four, as before.

`[MODEL]`, from the simulator (`test_n3_scan_out.c`: made-up camera, receiver, VSYNC stamps, `VIDEO0` and LCD; the drawing code is the real one). From the antenna to the LCD's row 540, for the middle of a field:

| Camera | Mean | Longest | |
| --- | ---: | ---: | --- |
| NTSC, also 100 ppm faster or slower | 14.9 ms | 22.6 ms | one picture twice in 17 s, none put together from two |
| 60.00 fields a second | 11.1 ms | | |
| 262 lines | 17.7 ms | 26.0 ms | |
| PAL | 21.0 ms | 29.4 ms | 10 shown twice a second |

Not in there: the camera and the LCD's response. The same limits as for the film of the scan hold: one unit, only rows 60 to 947 were filmed. The simulator calls the drawing part without its thread. Starting and stopping the thread
again and again (menu, clip, no signal) ran on a PC only (`test_n3_scan_thread.c`) `[OFFLINE]`; on the goggles it started once in each of four sessions. A session killed twice over can leave the LCD at 59.94 Hz, if the launcher's restore fails as well:
the log then says `the LCD is not at 60 Hz: whole pictures`, until the goggles are switched off and on.

## What runs in step (bench file `lcd_step`)

There is nothing to choose. The NTSC column ran on goggles on 2026-12-25 `[LIVE]`, the rest is `[OFFLINE]`:

| | Steady NTSC | PAL, or a standard not known yet |
| --- | --- | --- |
| Decoder | HYBRID, with the user's deinterlacer (ADAPTIVE by default) and filters | the same |
| Strips, lines | 64/64/32/32/24/24, the last strip's rows handed over while it is drawn | four, handed over whole |
| ADAPTIVE's rows | shared over the decode threads | on the decode thread |
| Scaling, submission to `VIDEO0` | cubic, complete pictures | the same |
| LCD | 59.94006 Hz, in step with the camera | stock 60 Hz |
| Antennas, status line, colour | as set | as set |

- **Back to 60 Hz:** PAL or a replayed clip (after 1 s), no picture for 45 s, a camera that drifts too fast,
  the give-up rule, or a panel that took a change badly. The picture then runs as before, only not in step.
- **`analog.conf`:** an old `low_latency=` gives one line in the log and nothing else. A saved `preset=` is not read: Quality (the older decoder, about 36
  pictures/s) runs only after `set-preset 0` in `analog.cmd`, until the next start. The Decoder tile is gone.
- **The picture against the old Off** `[OFFLINE]`: not the same bytes, because the line grid is fitted again for each strip. On a clean signal at most 0.0075 % of
  the bytes are more than two codes off, at CNR 10 dB up to 1.26 %, at 6 dB up to 12 %. Neither is better: 48 cases against the clean picture differ by
  -0.008 dB PSNR on average, -0.1 dB at worst.

**What it should bring** `[MODEL]`, calculated from logs, from the antenna to light on the LCD, without the camera and the LCD's response:

| | Typical |
| --- | ---: |
| The old Off with Quad: 4.4 ms computing after the field, then 10.4 ms waiting for the LCD, on average | 32.5 ms |
| In step | about 24 ms, with Chroma smooth about 25 |

The first lock starts 0.8 ms later than these assume, and the drift moves the wait by a few ms over a lock. A calculation is not a measurement: only a film
can say what a pilot gets.

## Changes that are on for every picture

Times are `[LIVE]`. "Same bytes" is `[OFFLINE]`.

| Change | Effect | Where |
| --- | --- | --- |
| The three scaler threads share the last rows, and a field is drawn as soon as the renderer wakes | decoded field to `VIDEO0`: p50 -0.17 ms, p95 -0.10 ms (Standard). Same bytes | `tail_take` |
| The I/Q thread first publishes the sample the decoder waits for | about -0.08 ms at p50 and p95. Same bytes | `iq_cut_at_need` |
| The interpolated FP16 samples are used again in the comb | USB to `VIDEO0`: median -56 µs, p95 -121 µs. Same bytes; 183,296 B more decoder state. In the merged decoder the lines `hx` of ANALOG_RESEARCH §44 do this | `hx` |
| The status line's blends are kept between pictures | decoded field to `VIDEO0`: p50 -0.54 ms, p95 -0.80 ms. Single slow pictures remain (17.9 ms cached, 13.5 ms uncached). About 700 KB | `n3_ui_cache.h` |
| What is new on the picture (menu, message, status line) makes only the rows under it be drawn again, not all rows below it | the first picture with the menu open goes out about 7 ms sooner `[MODEL]`. Same bytes. Not timed on goggles | `overlay_again` |

What the filters cost `[LIVE]`, in the closing decode / USB to `VIDEO0`, median, strong signal: Streak filter +532 / +938 µs, Mono comb in monochrome
+346 / +316 µs, Weak-signal adapt +8 / +8 µs, Chroma smooth within the variation. This was with whole last strips. `[OFFLINE]` Chroma smooth finishes a strip's
borders after the render; its last rows now go out early too, with the same bytes.

## The end of the field

The last strip can only start when the field has ended, so a shorter one is ready sooner. 24 lines is the least that three
threads still share, and the old Ultra's 560 rows need exactly 128 lines, so the first two strips stay at 64.

| Strips, Dual, µs `[LIVE]`, BOB, no filters | Standard: last samples to `VIDEO0` p50 / p95 | Ultra: last samples to lower rows drawn p50 / p95 | Decoding per field |
| --- | ---: | ---: | ---: |
| 64/64/64/48 (the old Off) | 2202 / 2432 | 2890 / 3082 | 7163-7302 |
| **64/64/32/32/24/24** | **1503 / 1707** | **1498 / 1778** | 7380-7484 |
| 8 of 30 (`exp_strips8`) | 1568 / 1826 | 1860 / 2124 | 7542-7688 |

The rows of the last strip also go to the renderer while the strip is decoded (`cfg.rows_done`, `tail_follow`) `[LIVE]`: 0.37 ms sooner at the
submission in Standard, with the same bytes. The LCD's phase follows, so this becomes latency.
`[LIVE]` In Off, 64/64/64/48 instead of four strips of 60, together with the shared last rows: p50 4.07 to 3.76 ms, p95 4.86 to 4.41 ms from the signal's
field clock to `VIDEO0` (one 50 s run, old and new in turn every second).
**How long six strips take with ADAPTIVE, all filters and Quad is not measured**, above all at 20 MHz.

## The LCD in step with the camera

The camera sends 59.94 fields/s and the stock LCD runs at 60 Hz, so a finished field waits between 0 and one whole
refresh, and every 16.5 s a picture is shown twice or left out. With 2145 x 1155 total pixels instead of 2200 x 1125, at the
same 148.5 MHz pixel clock, the LCD runs at exactly 60000/1001 Hz and the wait stays the same.

| LCD `[LIVE]` | `VIDEO0` to the display's buffer change, median / p95 |
| --- | ---: |
| 60 Hz | 7.81 / 15.66 ms |
| 59.940059 Hz, phase chosen | 2.86 / 4.79 ms |

The rate alone is not enough: a first test at 59.939 Hz without a chosen phase had a *longer* median wait (12.15 ms). So the watcher (`n3_lcd_phase.h`)
measures the phase over 0.6 s, waits at 60 Hz, where it moves by 1 ms a second, until a push will come 4.5 ms before its VSYNC, and then changes the timing.
The first lock therefore takes up to about 17 s. The moment for it is half a second long. `[LIVE]` In one of six starts on 2026-12-25 it took 32 s: some 20 pictures were missing at about
that moment (it matches in time, not proven), and the watcher waited for the next one. Now it counts on from its last look when the phase cannot be measured, as it does after a correction, for at most 3 s without a
picture. `[OFFLINE]` No loss of up to 2.5 s cost a round any more. The price: another camera on the same channel that takes over within such a loss gets a wrong phase more often. That is corrected after about 10 s. The first phase measured in such a
lock tells: within 0.5 ms of the count it was right, and the lock is treated like a measured one.
`[OFFLINE]` from here to the end of this section, on a simulated display:

- **The camera's clock drifts against the LCD's.** The owner's camera does by about -8.5 ppm `[LIVE]`, that is 0.5 ms a minute: the VSYNC comes nearer. The watcher measures this in the lock.
  Later locks start 3.3 ms before the VSYNC plus what the drift takes in five minutes, 8.4 ms at most.
- **Lower limit 2.9 ms**, 2.7 until 2026-12-25. A push needs 1.25 ms before its VSYNC; the rest is for late ones. The upper limit follows the drift.
  `[LIVE]` Pictures missed in the reports of 2 s in step, all six runs of that day: 26 in 302 from 3.5 ms on, 13 in 76 from 3.0 to 3.5, 17 in 26 below 3.0, all 17 in one run. The one correction seen came at a mean of 2.54 ms, because a single
  reading back in the range starts the 6 s anew. `[MODEL]` With 2.9 it comes at about 2.75: some 30 % fewer missed pictures in a flight of 5 minutes, for 0.2 ms more delay on average (0.3 at -7 ppm). A limit of 3.0 is too near to the target
  of 3.3 for a camera without drift: a lock may begin 0.4 ms below it.
- **A correction** is two changes, back to 60 Hz and a new lock. It comes when the phase was outside for 6 s, and at least 60 s after a lock if the drift explains it, 120 s if
  not, 10 s with another camera. A signal that breaks for less than 3 s now and then does not hold it up. When one is due within two minutes and the picture is gone for 0.5 to 3 s,
  the change back to 60 Hz is made then, unseen. The new lock follows up to some 17 s later, with the picture on.
- **Just before a correction the lock is about as good as 60 Hz, not better** `[MODEL]`: some pushes later than the 95th percentile still miss, near the transmitter about 1.6 % of all at 2.7 ms, 0.4 % at 3.3
  and 0.07 % at 4.2; weak 3.9, 2.0 and 1.0 %.
- **A camera more than 33 ppm off** would need more than one correction in three minutes. It stays at 60 Hz until the next channel change. That is known after 20 s in step.
- **A camera that sends 262 or 263 lines a field** (about 1900 ppm off) is known after 4 s in step. It may be there for a moment only, at a switch between two cameras, so the watcher tries again a
  minute after that lock, at most twice on a channel. With the usual camera back it is in step again then `[OFFLINE]`.
- **At most 40 changes a session.** After that 60 Hz until Analog starts again.
- **While the menu is open** no phase is judged and no lock begins. Going back to 60 Hz still works.
- **Display turned off by DJI's side:** only the one word that says so is read, nothing is written, and the watcher locks again afterwards. That holds at the start, at the end and in `--lcd-restore` too.
  Only the way back from 59.94 Hz at the end of a session asks the driver, which may turn the display on. Should it go off within 60 ms after a change, the watcher does that too.
- **The VSYNCs are stamped by a thread above the renderer** (`SCHED_FIFO 21`), as before only for Ultra. Else the stamps of VSYNCs that come while the renderer draws, about 8 to 10 ms after the end of a field `[MODEL]`, would be late,
  and the wider range reaches that far.

15 minutes with cameras of different clocks `[MODEL]`: jitter ±0.6 ms, one push in 20 up to 2.5 ms late. That share is an `[ASSUMPTION]`, so the last column compares cameras and does
not predict a flight.

| Camera, ppm | Changes | Out of step in all | Least mean push to VSYNC | Pushes that missed their refresh |
| ---: | ---: | ---: | ---: | ---: |
| -50 | 2, then 60 Hz | 858 s | 2.47 ms | 19 of 2445 |
| -30 | 10 | 54 s | 2.64 ms | 143 of 50678 |
| -9 | 6 | 33 s | 2.75 ms | 159 of 51911 |
| 0 | 2 | 8 s | 4.56 ms | 0 of 53432 |
| +9 | 6 | 15 s | 3.36 ms | 34 of 53004 |
| +30 | 10 | 31 s | 3.25 ms | 22 of 52061 |
| +50 | 2, then 60 Hz | 835 s | 4.53 ms | 0 of 3870 |

### Phases for early rows

The renderer writes the phase it wants once a turn, `n3_lcd_want_early` with `early_rows`, else `n3_lcd_want_beam`: both write the same word, and the watcher acts on whatever it reads there. `n3_lcd_want_early` asks for another phase: the mean time from the end of a field to the VSYNC that begins to show it, +3000 to -8000 µs. Below 0 the VSYNC comes first, and the rows below the scan are
drawn while it runs. `n3_lcd_early_range` names the range around it. The rules are those of complete frames, with three differences. All `[OFFLINE]`, on the simulated display:

- With a known drift a lock begins up to half a life (150 s) to one side of the wanted time, never closer than 0.2 ms to an end of the range.
- A camera that would cross the range in less than two minutes (over 15 ppm for a range of 2 ms) gets complete frames until the next channel change.
- The phase leaves the range by up to 0.3 ms before it is corrected, 0.85 ms with a camera 30 to 50 ppm off: 6 s outside, seen through a mean that is itself up to 0.2 ms off.

A move from one kind of phase to another is a correction: two changes of the 40.

### fast_lock: in step in under a second

**Not proven on the panel. Film it first ([below](#the-film-before-fast_lock)).** A frame begins when the controller's output is turned on. With the bench file `fast_lock` the watcher turns the output off in the gap after a
picture, writes the timing, and turns it on up to 6 ms late, so that the VSYNC comes at the right moment. One such restart moves the phase by up to 6 ms, so up to three are made, some 0.1 s apart. The longest time from VSYNC to
VSYNC is 22.5 ms `[MODEL]`. None of 375 changes *by the driver* with less than 24.5 ms was black `[LIVE]`, but the driver may treat the panel's link otherwise.

- **At the start** the first pictures are drawn and held back until the camera's phase is known, 0.35 s, and the LCD is in step. In step 0.6 s after the first field in the simulation, plus what the disk needs to sync
  `lcd_step_mark` beyond that. After 0.9 s the picture is shown in any case, and the lock comes the slow way. Restarts that have begun by then are finished first (0.98 s at most, also with a slow disk or log `[MODEL]`).
  If the watcher is killed while the picture is held back, the renderer notices it at the next field, gives 60 Hz back and shows the picture.
- **In flight** only while the picture is gone: a correction that is due soon, or a move to another phase. All else goes the slow way, also a new camera. A clip or a picture of another standard that takes the place of
  the camera's is a picture too: no delayed restart then.
- **One fault ends it for the session:** the link's error word, no VSYNC after a restart, or no gap found. The driver then gives 60 Hz if needed.
- **Nothing waits for the disk while the renderer must be silent:** `lcd_step_mark` and `lcd_delay` are written before, and `lcd_delay` is removed after. If the picture is back by then, there is no restart.
- **A dark LCD must not last.** The renderer pushes nothing during the restarts. The watcher says in shared memory when it turns the output off (`dark_by`), and takes that back when a VSYNC has come. If none came for 60 ms, the renderer kills the
  watcher and asks the driver for 60 Hz. With watcher or renderer killed at any moment the LCD was dark for 46 ms at most, with a watcher that slept too long for 80 ms `[MODEL]`. If both are killed inside the pause, the LCD stays dark until the launcher's
  `--lcd-restore` or the next start: both count an output that is off as a fault.
- **DJI's side turns the display off:** outside the pause it is only looked at, as ever. The watcher reads the output's word back right after it turned the output on, so if it is off later, that was DJI's side. Inside the pause of up to 6 ms the two
  cannot be told apart, and the display is turned on again.

### When the lock does harm

The renderer counts the refreshes that passed without a new picture because a push came late (`missed=`, `n3_miss` in `n3_lat_stats.h`). In step, that is every refresh that repeats a picture. It gives the lock up, until the next
channel change, after five reports in a row (10 s) in step in which either

- every report missed at least 1 refresh in 20, all together 1 in 10, and at least twice what 60 Hz would miss with the same lateness, or
- `rt_drops` of the receiver rose in every report, at least twice as fast as at 60 Hz. This needs five reports at 60 Hz first, so it cannot fire when the LCD locks in the first 10 s.

`[ASSUMPTION]` The thresholds are chosen, not measured. On a weak signal the pushes scatter: in 32 of 178 windows of 2 s in the logs of a weak session they came more than 2.4 ms after the median
`[LIVE]`. No phase limit helps there; this rule has to. `[MODEL]` On a weak signal it can also fire in the last minutes of a lock, where a correction would have helped: in 11 to 25 of 100 simulated sessions
of 15 minutes at -9 and -4 ppm. Even so, fewer pictures were repeated than at 60 Hz.

### Who gives 60 Hz back

A separate process (`n3_lcd_watch`) owns the timing. It only starts from the known stock timing and checks what it wrote. Until the first steady NTSC field it writes nothing, unless a killed
session left the other timing behind. With `no_lcd_step` it does not run.

| What ends | 60 Hz comes from | |
| --- | --- | --- |
| Analog, normally | the watcher, before the renderer ends | `[LIVE]`, in the old modes |
| the renderer, killed | the watcher, after at most 0.7 s `[MODEL]` | `[LIVE]`, in the old modes |
| the watcher, killed | the renderer, with its next 2 s report (`n3_lcd_check`), or at the next field while `fast_lock` holds the first picture back. There are reports only while pictures are shown | `[OFFLINE]` |
| both | `n3_analog_launcher.sh`, in the stop or the next start: it runs `n3_analog_disp --lcd-restore` (`n3_lcd_restore.h`) | `[OFFLINE]` |

- **One writer at a time.** The renderer and its watcher hold a lock file (`lcd_watch.lock`), and the restore takes it alone. It waits 5 s for both to end, else it leaves the display alone, and it is
  given up after 3 s, so DJI's UI comes back in any case. After a normal session it only reads.
- It is skipped with an older renderer in `/vendor`, which does not know the option. Then the timing stays until Analog starts again or the power is off.
- A watcher that hangs without ending is not noticed.

**After a crash.** `lcd_step_mark` is written and synced before each change, and removed a minute after it or at a clean stop, also one before the first picture. Only the last change of a session does not wait for the sync. A stop during
an earlier sync does wait for it, up to 3.1 s with a disk that needs 3 s `[MODEL]`, and the launcher waits 5 s for the watcher. A start that finds it stays at 60 Hz for that session. The next start in a row
that finds it, or a link that three restarts of the display did not cure, writes `lcd_step_off`: 60 Hz until another version is installed (installing the same one again does not count).
So **switching the goggles off within a minute after a change costs the next session its low latency**, unless that runs the clean stop. Not known yet.
**Open, for the owner to decide:** the memory lasts one session. Goggles that hung at every change would do so in every second session `[MODEL]`, because the good session at 60 Hz in between removes the mark.

## Blackouts at a timing change

The driver's own change (`ioctl 0xc4204423`) turns the output off, sleeps and turns it on: about 24 ms without a VSYNC.
`[LIVE]` The longer that gap, the more often the panel goes black for about 70 ms: 3 % of changes under 25.5 ms, 54 % at 28 to 29 ms.

**So the renderer changes the timing without that pause** (`n3_lcd_regs.h`). The controller takes new timing words only
when its output is turned on. The watcher turns it off and on at once through `/dev/mem`, 37 µs after the end of a picture,
when the panel gets no picture anyway. It writes only words that the driver itself writes for these timings, and only if the DSI
host has the version found on the N3. Nothing is stored: a power cycle removes it.

| Films of one N3, 30 fps `[LIVE]` | Changes | Panel black |
| --- | ---: | ---: |
| Driver's change, renderer drawing | 450 | 38 |
| Driver's change, renderer quiet | 450 | 6 |
| Change in the controller (28 of them in the running app) | 696 | 1 |
| Change in the controller and a link reset in the same gap | 32 | **32** |

The controller's change is not shown to be better than the driver's with a quiet renderer: another film (240 fps) had 1 blackout
in 440 of those. Most changes show a glitch of about one film frame. Rates are for comparison: in use, changes are minutes apart.
`[MODEL]` With the owner's camera a flight of 15 minutes has about 6 changes. At the rates here and below, about 1 such flight in 100 sees a black flash,
and about 6 in 100 need a link reset. The count of blackouts is small: up to five times as many would still fit it.

What can go wrong, and what the watcher does about it at every pass (45 ms):

- `[LIVE]` **About 1 change in 100 leaves the panel's link failing** (DSI `INT_ST1` bit 19, some 220,000 interrupts a second). Left
  alone, that hung the goggles after about three minutes. The link is reset in a *later* gap, up to three times, and else the
  driver starts the display again.
- **Never reset the link in the gap of the change.** It prevents the failure but blackens the panel every time (table).
  VSYNCs stay regular meanwhile, so a steady VSYNC does not prove that the panel is lit.
- `[LIVE]` **The link can be a little off instead:** one error in every frame, often until a reset. In 3 of 14 such periods on
  film, all three at a bench-only timing, the whole picture jumped sideways, in none of the 154 others. The app jumped alike
  in one Ultra period, but without a log of the link. Four passes in a row with an error reset it too.
- **The link's error interrupt goes on again only when the link is well** `[OFFLINE]`. If neither resets nor the driver cure it, the
  interrupt stays off and the log says `still fails`: left on, it hangs the goggles.
- **The driver may start the display by itself**, at 60 Hz, all it knows of. The watcher notices and locks again. For the
  same reason `/proc/display/timing` goes on answering 60 Hz.

If the controller cannot be used, the driver makes the change. Then the renderer draws nothing meanwhile (the picture stands
still for 41 ms, median), the driver's two kernel threads go above the decoder, and the decoder's threads go to normal
scheduling and take their priority back by themselves after 60 to 100 ms. `[LIVE]` In 198 changes each, gaps over 24.5 ms fell from 24
to 2. That it blanks less often is `[ASSUMPTION]`: this part was not filmed.

## The old modes, for comparisons

`old_latency_mode` ([below](#for-the-bench)) starts one of the three modes there were before. The receiver's side equals them `[OFFLINE]`. The LCD's side does not:
Standard has the new target and limits instead of 3.7 ms and 2 to 6 ms. Standard and Ultra measure the phase over 0.6 s instead of 3, correct it by the new rules, stop at 40 changes and stay at 60 Hz after a crash mark. In all three
the VSYNCs are stamped by the higher thread, so that `missed=` can be compared. **For a comparison take 0**, whose LCD is never touched, or the binaries of round 1.

| | 0, Off | 1, Standard | 2, Ultra |
| --- | --- | --- | --- |
| Decoder | the user's settings | HYBRID, BOB, no Streak filter or Chroma smooth | as Standard |
| Scaling | cubic | bilinear, both directions | as Standard |
| LCD, stable NTSC | stock 60 Hz, never touched | in step, phase follows the submission | in step, phase follows the end of the field |
| Submission to `VIDEO0` | complete picture | complete field | upper 560 rows, the others drawn ahead of the LCD scan |
| NTSC strips, lines | 64/64/64/48 | 64/64/32/32/24/24 | as Standard |
| Status line | as set | not drawn | not drawn |

With 1 and 2 the give-up rule is off. The menu shows Status, Streak filter and Chroma smooth as set, although they have no effect then.

### Ultra: rows ahead of the scan

*Beam* in the code and the log. A surface goes to `VIDEO0` with its upper 560 rows drawn, about 3 ms before the field ends. The LCD needs 8.1 ms to reach row
560, and the renderer draws the others in that time. The price is a tear now and then. The rules are in `n3_beam.h`, the sending in `beam_send`. The code stays for later steps.

- **Complete frames instead**, from the next field on: with a menu, message or card on the picture, an unknown VSYNC, too little time
  before the scan, or a frame still waiting in `VIDEO0`. Ultra comes back after four complete fields, the last three of them good.
- **A field that does not end in time** is replaced by the newest complete one, and Ultra stays off for a second.
- `[LIVE]` **A surface the display keeps one refresh too long:** the next field goes out early and takes its place, so one field is not shown. 5 times in 5.2 minutes. Why the display does it is not known.
- `[LIVE]` **One field with poor sync** is accepted if it ends on time: with one forced every 300 fields, no pause in 9 events (before, about 20 fields each). With a real torch one of 11 light
  changes still caused a pause of 12 fields, when the receiver lost two fields.
- `[LIVE]` **Two fields may end up to 2 ms more or less than one period apart**, since two antennas deliver in 1 ms steps. With
  1.4 ms Ultra fell back 23 times in about a minute, with 2 ms 2 times.
- `[LIVE]` **Phase:** the VSYNC comes about 1.5 ms after the end of the field. In four locks each way a field ended 1.78 ms before its VSYNC, 2.80 in the first version (Standard: 5.15 and 5.58, from the last
  strip's rows). 16 minutes had no late field and no VSYNC gap. After three fields without enough time, later locks use the first phase.
- **A complete frame in this phase** misses the VSYNC and waits for the next, 17 to 19 ms after the end of the field.
- `[LIVE]` **Weak signal.** Anything drawn stops the early rows, and below -62 dB the HUD shows its left corner. In 18 minutes 95 % of the fields went early at -60 dB, 80 % at -62, 54 % at -63 and
  15 % at -64. So Ultra runs as Standard when the mean of the last 2 s is below -62 dB, or at the first loss of sync below that. It returns after 30 s at the earliest, once the signal has had sync at -61 dB or
  better for 3 s. Each way moves the LCD to the other phase: about 12 s at 60 Hz to Standard, 2 s back.

`[LIVE]` **Recording** never uses the surface on the LCD: both formats copy the receiver's complete field. An MP4 + HUD clip of 161 s on an SD card lost no picture in Standard or Ultra, which send
single fields. The normal way sends whole 480-line pictures, as Off did, and Off lost 16 % of one clip (issue 68, ANALOG_RESEARCH §46.4). The repair has not run on goggles.

## Early rows in step (bench file `early_rows`)

`[OFFLINE]` and `[MODEL]`: nothing of this has run on goggles. Without the files `lcd_step` and `early_rows` nothing below happens.

| In the file | A field goes to `VIDEO0` | End of field to VSYNC |
| --- | --- | ---: |
| 1 | with 560 rows drawn, the old Ultra's phase | +1.5 ms |
| 2 | after the first of the six strips | -2.8 ms |
| 3 | after the first of eight strips of 30 lines | -7.4 ms |

- Also 480-line ADAPTIVE frames, with the status line and messages on them. The rules are `early_*` in `n3_beam.h`, the sending is `early_send`.
- **Every row has its own deadline:** the scan, less 0.5 ms that the display may read ahead `[ASSUMPTION]`, less 0.3 ms to draw 16 rows. What is not decoded by then
  comes from the last complete field, for that one refresh. The next field goes out as always.
- **Complete frames instead** with the menu open, a clip, a scan, PAL, the receiver's own strip, a VSYNC outside the phase asked for, or too little time for the push. Lost samples and another
  channel need four fields on time first. Poor sync, a sudden change of light or one field that ends late do not stop early rows.
- **Weak signal:** after 10 s with fewer than 85, 65 or 40 % early fields (1, 2, 3), or more than 4 % repeated pictures (or more than complete frames had in this session), complete frames. Once a
  session. The rule that gives the lock up counts anew from there, so 60 Hz follows only if complete frames do harm too, in five reports of their own. Back after 3 good minutes, with the menu open or no picture.
- The LCD's phase comes from the watcher (`n3_lcd_want_early`, `n3_lcd_early_range`). Early rows begin 0.7 s after a lock, when the VSYNCs are counted anew (`n3_lcd_beam_ready`): before that the calculated scan was up to 1.4 ms wrong `[MODEL]`.
  They stop 40 ms before a change.
- **Status line and messages** are drawn with the rows then, from the list of the picture before (at most 40 ms old), so nothing on it holds up the last rows; its values are one picture old. If other rows are covered than before,
  those are drawn again. Without the file every picture has its own list, as always (`early_ui`, `tests/test_early_ui.py`).
- The recorder copies the receiver's complete field, never this surface.

## Glass to glass

`[LIVE]` Light to screen, counted in 240 fps frames (4.17 ms each) from a torch, NTSC on F1, two antennas, tethered, 24 December 2026:

| Mode | Frames | Mean |
| --- | --- | ---: |
| Standard | 12 14 13 12 14 12 | 53.5 ms |
| Ultra | 10 13 11 11 12 13 12 12 | 49 ms |

The difference, 4.5 ms, has an error of about 5 ms. **Off was not counted in this session, and the normal way of today never**, so these figures give no gain. If they are right, camera and LCD response take about
31 ms, and nothing in the goggles alone gets under 30 ms with this camera. They were never measured alone.

## Not tested, or open

- **Everything under "When the lock does harm" and "After a crash" on goggles, and "What runs" beyond the six runs of 2026-12-25.** The list: [AGENT_KT §7.2](AGENT_KT.md), item 12.
- Live PAL. Its strips and I/Q cut points ran on synthetic signals only.
- More than one N3, and more than one camera's drift. The register words and the DSI version are from a single unit.
- More changes a session than before. One correction for drift has been seen on goggles (2026-12-25, after 3 minutes, in step again after 12 s), with the lower limit of 2.7 ms.
- Heat and battery with the LCD in step for a whole flight.
- **The phases for early rows and `fast_lock`:** never on goggles.

## For the bench

Files in `/data/local/tmp/odji/`. None is needed in normal use.

| Switch | Effect | Read |
| --- | --- | --- |
| `old_latency_mode` with 0, 1 or 2 in it | the old Off, Standard or Ultra, in the receiver and the renderer. Anything else in it is ignored | at start |
| `lcd_step` | whole pictures and the LCD in step with the camera, the way before 2026-12-26 | at start |
| `early_rows` with 1, 2 or 3 in it | early rows, see above. Only on NTSC with `lcd_step`, not with `old_latency_mode` or `no_lcd_step`. Anything else in it is ignored with a log line | at start |
| `early_hold` with 20 to 400 in it | with `early_rows`: rows from 720 on are drawn only when the calculated scan is so many rows away. For a film: the smallest number without old rows in the picture's lower third shows where the scan really is | at start |
| `no_lcd_step` | whole pictures at plain 60 Hz: neither rows ahead of the scan nor the LCD in step. To compare with | at start |
| `fast_lock` | only with `lcd_step`: the phase is set by delayed restarts of the output ([above](#fast_lock-in-step-in-under-a-second)). Film it first | at start |
| `hw_replay` | MP4 clips play on the hardware decoder, in a process of its own; at any error the software decoder goes on (`n3_vdec.h`). First run `n3_analog_disp --vdec-check CLIP.MP4` | at start |
| `lcd_step_off` | as above, written by the watcher itself; delete it to try again | at start |
| `lcd_delay` | not a switch: the watcher's note that a delayed restart is about to be made or under way. One that is found at a start was cut short, and the output is put right | at start |
| `exp_beam_early` | the old Ultra's phase earlier by the µs written in it (0 to 3000; 0: the first phase). Without the file 1000 | before a lock |
| `no_beam_replace` | a busy queue ends the old Ultra's early rows, as before | with every report |
| `no_ultra_hold` | the old Ultra stays Ultra on a weak signal | at start |
| `no_tail_overlap`, or `set-tail-overlap 0` in `analog.cmd` | the last strip goes to the renderer whole | at start / at once |

`exp_race` (`n3_vsync.h`) works only with `no_lcd_step` or `old_latency_mode` 0. `exp_di_par` and `exp_ll_adaptive` are gone: what they did is normal now.
`set-low-latency 0` in `analog.cmd` is the normal way, `1` the old BOB without filters, so an older renderer still works.

A line every 2 s in the renderer's log says what the LCD does (`[LIVE]` in this form since 2026-12-25; the numbers here are made up):

`state: timing=whole why=locked phase_us=4310 drift_ppm=-9 lcd_changes=1 missed=0 vsync_wait_us=5900 vsync_late_us=60 lat_p99_us=2100 ant=QUAD ants=QUAD4R load=62%`

| Key | Meaning |
| --- | --- |
| `timing=` | `whole`: in step, complete pictures. `early`: early rows (`early_rows` 1, or the old Ultra). `race`: rows just ahead of the scan (`early_rows` 2 and 3). `stock60`: 60 Hz. `rows`: rows ahead of the scan |
| `why=` | `locked`, `waits` (for the phase), `menu`, `no_picture` (the lock may still be kept), `not_ntsc`, `camera_drifts`, `missed`, `overload`, `change_limit`, `output_off`, `panel_link`, `crash_mark`, `lcd_step_off`, `no_lcd_step`, `no_mark` (the mark cannot be written), `gave_up` |
| `phase_us=` | mean time from a push to its VSYNC, as last measured in a lock |
| `drift_ppm=` | below 0 the VSYNC comes nearer. `na` until a lock has lasted 20 s |
| `lcd_changes=` | timing changes in this session |
| `missed=` | refreshes that a late push missed in these 2 s. At 60 Hz near the transmitter about 0 to 2 `[MODEL]`. `na` with the menu open, without NTSC, or just after a change |
| `vsync_wait_us=` | mean time from the end of a field to the VSYNC that shows it `[MODEL]`. `lat_us` stops at the push and leaves that wait out |
| `vsync_late_us=` | the latest VSYNC stamp of these 2 s against their own pace. Above about 500 the stamps wait for a busy core, and `phase_us` and `missed` are not exact |
| `lat_p99_us=` | the 99th percentile that belongs to `lat_us` |
| `load=` | the renderer's main thread, in % of one core, without its two helpers |

Only with `timing=rows`. `lat_us` is 0/0 then: a picture is handed over before it is drawn. `fps=` counts what was sent, not what was decoded.

| Key | Meaning |
| --- | --- |
| `rows=` | `ahead`: it runs. `whole`: whole pictures now (menu, clip, no signal, too many late rows). `no_clock`: the VSYNC's clock is not known yet, or the LCD is not at 60 Hz |
| `pictures=` | sent in this way in these 2 s |
| `held=` | refreshes that showed the last picture once more |
| `rows_late=` | pictures with rows of the picture before, or drawn too late |
| `left_out=` | pictures never shown, to get back a refresh that a stall had cost |
| `close=` | pushes that ended under 1.25 ms before their VSYNC: they may have missed it |
| `behind_rows=` | rows drawn after the scan had begun them. Has to be 0 |
| `need_us=`, `extra_us=` | how much later than the scan's own pace a field comes in; the reserve added after late rows |
| `rows_load=` | the drawing thread, in % of one core. `load=` is the main loop on the same core, without it |
| `clock_late_us=`, `clock_lost=` | how late the VSYNC stamps are, mean and most; how often their clock began anew |
| `vsync_wait_us=` | as above, from this thread. Below 0: the VSYNC came before the end of the field |

Only with `early_rows`:

| Key | Meaning |
| --- | --- |
| `early=` | fields sent early / fields that could have been |
| `early_wait=`, `early_phase=`, `early_margin=`, `early_queue=` | why others were not: fields not steady yet, the VSYNC is not where it should be, too late for the push, `VIDEO0` still has too many |
| `late_strips=` | times rows of the last complete field had to be used |
| `left_us=` | the least time from drawing a row to the calculated scan |
| `torn_rows=` | rows drawn after the calculated scan had passed them |

With `fast_lock` each restart has a line, `LCDPHASE delayed restart 1: output off 4966 us (asked 4966), 21421 us from VSYNC to VSYNC, link word 0x0, still 4754 us to the phase`, and the result one:
`locked 59.94006 Hz before the first picture, 533 ms after its first field` or `phase set while the picture was gone`. `no more delayed restarts in this session` names the fault.

`LCDPHASE` lines report each lock, each return to 60 Hz with its reason, and link resets. With the old Ultra a `beam:` line every 2 s counts the fields sent early, the others by reason (`wait`, `phase`, `margin`, `queue`, `late`)
and gives the least time left before the scan. A change made in the menu is logged as `menu: name = value`.

### The film before fast_lock

`n3_lcd_film` shows a picture for a phone at 240 fps and changes the timing 0.6 s apart: from 60 to 59.94 Hz with a delay, from 59.94 Hz to itself with a delay, and back to 60 Hz without one. The delay is 0, 2, 4 and 6 ms in turn. It is not in the
bundle. `[OFFLINE]`: it was built, and its changes ran on the simulated display.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File device/analog-sdr/film/build_lcd_film.ps1
adb push build/n3_lcd_film device/analog-sdr/film/n3_lcd_film.sh /data/local/tmp/odji/
adb shell "chmod 755 /data/local/tmp/odji/n3_lcd_film; sh /data/local/tmp/odji/n3_lcd_film.sh 24" > film.log
```

The two numbers are the round and its delay in ms, the squares under them the next change of the round (the third is the one without a delay). `n3_lcd_film.sh 24 6000` makes all rounds with 6 ms. `film.log` has the time, the gap and the link's word of each
change. It runs with DJI's UI stopped, refuses beside a session, ends after three faults or two minutes, and gives 60 Hz and the UI back, also when the connection to the PC ends meanwhile (tested with stand-ins on the PC; how the goggles' ADB ends a shell is an `[ASSUMPTION]`). Look for a black picture, a picture that jumps sideways, and lines that stay.

`[LIVE]` 2026-12-25, 72 changes on the bench goggles, no black picture. The picture jumped sideways for 1/60 to 1/30 s, or was scrambled for about 0.07 s, at 19 of 24 changes back to 60 Hz without a delay, and at 9 of 12 with 0 ms, 0 of 12
with 2 ms, 0 of 12 with 4 ms and 2 of 12 with 6 ms.

### The film of the scan

`n3_scan_film` answers another question, and leaves the LCD's timing alone: how late may a row still be written into the surface that the LCD is drawing? Rows written just ahead of the scan would need no change of the LCD's timing at all.
Each refresh gets a new surface, and eight blocks in it get their new colour 12, 8, 4, 3, 2, 1.5, 1, 0.5, 0 and -1 ms ahead of the scan (the number in the picture). White and red blocks were in time, black and grey ones too late; -1 ms has to be
black. The film shows how far ahead of its scan the display reads.

`[LIVE]` on the bench, 2026-12-26, one run at DJI's 60 Hz, filmed at 120 pictures a second: all blocks were in time from 12 down to 0.5 ms, and all were too late at 0 and -1 ms, in both rounds and in every picture between the changes. The rows were in memory 476 to 501 µs ahead
at 0.5 ms and -32 to 1 µs at 0; the log counts no disturbance. So `VIDEO0` reads the surface itself, row by row with the scan, no earlier than about 13 µs + 14.8 µs a row after the VSYNC callback. A row written after the push is shown in the same refresh.

What this run does not show:

- The times count from the VSYNC callback plus 33 lines (489 µs). A constant offset of the callback stays hidden; a renderer on the same callback has the same offset. `early_scan()` puts row 0 at the callback, so 2 ms here are 1.51 ms there.
- Only rows 60 to 947 were tested, not the first 60 and the last 132. At 2 and 1.5 ms the first block cannot be shown.
- `VIDEO0` was alone: no radio, decoder, second plane or recording, and 0.2 MB of new rows a refresh, not 3.1 MB. The reserve that the renderer needs has to be measured in the renderer.
- It shows which rows were read, not when the LCD lights them. No delay was measured.

```powershell
adb push build/n3_scan_film /data/local/tmp/odji/
adb push device/analog-sdr/film/n3_lcd_film.sh /data/local/tmp/odji/
adb shell "chmod 755 /data/local/tmp/odji/n3_scan_film; N3_FILM=n3_scan_film sh /data/local/tmp/odji/n3_lcd_film.sh 2 4" > film.log
adb shell "rm -f /data/local/tmp/odji/n3_scan_film /data/local/tmp/odji/n3_lcd_film.sh"
```

`film.log` has the real lead of the rows for each number, and what disturbed it: late rows, late pushes, surfaces shown twice (a short white flash among black blocks), late VSYNC stamps. The same build script makes it.

The logs of the eight sessions before the last are in `/data/local/tmp/odji/old_logs/<number>/`, the highest number the newest, at most
256 KB a file. The PC app's report takes them along. `[OFFLINE]`

## Tried and dropped

All `[LIVE]` on the bench.

| Idea | Result |
| --- | --- |
| Wait until 1.5 or 3.5 ms before the predicted VSYNC | more drops and repeats |
| Hardware scaling | `VIDEO0` returned -1001, no V2D node found |
| Following the camera with small porch changes (one line more or less) | every change by the driver leaves a gap, and no QSync backend was found |
| Last strip of 24 lines behind three of 72 | p50 3.18 to 3.85-4.05 ms: the decoder starts it late |
| First 24 of the last 48 lines scaled early | p50 +258 µs, p95 the same |
| One helper thread instead of two in the last strip | slower (row rendering), or no gain (sync and line loading) |
| Fixed 52/24/24 split of the scaler threads | faster than 42/29/29, replaced by the shared rows |
| 128-pixel blocks in the FP16 renderer | no stable gain |
| Adaptive comb in explicit NEON | -42 µs median once, then one of 960 live rows differed |
| Polling for the commit instead of sleeping | 20 µs, for 0.7 ms of FIFO CPU time a field |
| M7 sends a USB slot at once (synchronous callback) | ready to call 473 to 0.3 µs, but it holds the producer for 60 µs each time |
| M7 stream task sends the slots itself | samples 0.24 ms earlier, but 1.4 ms more decoding a field and p95 0.40 ms later |
| Ultra's phase 1.8 ms later (13.8 ms before the change) | a field ends 4.4-4.7 ms before its scan instead of 2.2-3.1 |

## LCD facts for further work

From `/proc/display`, the device tree and static reading of the stock libraries on this firmware. The porch change itself is
`[LIVE]`.

- `VOP0` drives the panel: 148.5 MHz, 1920 x 1080 active; horizontal front/back/sync 190/88/2 and vertical 12/31/2, total
  2200 x 1125. The change to 59.94 Hz alters only the front porches, to 135 and 42.
- `ioctl 0xc4204423` sets and `0xc4204424` reads a detailed timing: 0x420 bytes, 13 timing words at +0x18. It works
  on a running port and restores the numbers, not the profile name.
- The pixel clock's PLL also is a possible parent of the eMMC and DSU clocks: do not change it.
- The HAL has modes that follow another VOP or an external VSYNC, but no software trigger for an external VSYNC was found, and
  its QSync entry is empty. There is no hardware genlock to the camera: Analog arrives as samples over USB.
