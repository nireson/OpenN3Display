# Head Tracking for PC Games Implementation Plan

**Status:** carried out by 2026-12-28. Task 6 Step 6 was not needed: the angles don't jump when the stream starts again. Not reached: the film for the delay, and proof that the stream starts no more than 0.5 s later (Task 9). The boxes were not ticked, so don't run it again. Results and open tests: `docs/AGENT_KT.md` §7.2, item 19. Where this plan and the code differ, the code counts.

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** While the goggles show the PC picture, head movement reaches OpenTrack 100 times a second, and the goggles' orientation stream is always switched off again.

**Architecture:** A small C program on the goggles (`n3_head_rx`, installed with the goggles menu) switches DJI's orientation stream on while a PC is connected and passes each pose on over TCP 5573. All its timing rules live in a pure header, `n3_head.h`, tested on the PC. In the app, `head_tracker.py` turns poses into angles and sends them to OpenTrack over UDP; it has its own connection, so a fault never touches the video.

**Tech Stack:** C (NDK clang for the goggles, host gcc for tests), POSIX sh (mksh on the goggles), Python 3.10+ with Tk, pytest.

**Spec:** `docs/superpowers/specs/2026-12-27-head-tracking-design.md` (approved 2026-12-27). Where the two differ, the spec wins, except for the points under "Settled while planning".

## Global Constraints

- TCP port 5573, one PC at a time, a new one replaces the old one. OpenTrack: UDP `127.0.0.1:4242`, six little-endian doubles `0 0 0 yaw pitch -roll`.
- Record to the PC: 32 bytes, `struct` format `<4sHHII4f`: `N3HT`, version 1, kind (1 pose, 2 status), counter, microseconds, `w x y z`. Status codes in the counter field: 0 ready, 1 busy, 2 no data, 3 start refused.
- PC sends one byte a second; 3 s without one means the PC is gone. The reader exits 10 s after its last PC left.
- Start: `/system/bin/dji_mb_ctrl -S test -R diag -g 25 -t 2 -s 0x15 -c 0x31 0100000000`; stop: the same with `0000000000`. Answered means exit code 0 and `00` as the first byte after `Resp message, len = N, data:`; the exit code alone is 0 for a refused command too (measured 2026-12-28).
- The orientation stream is never left on. Nothing in head tracking may stop, delay or fail a video stream.
- `/vendor` is written only by the existing menu transaction in `analog.py`. Streaming alone never writes there.
- Head tracking is off by default. No smoothing.
- Our new files are `GPL-3.0-or-later` and include no DJI library and no AnalG3N file. tinkerglass, OpenG3 and toolya are AGPL: facts only.
- `.sh` files stay LF. PowerShell 5.1: no `&&` or `||`.
- No AI or model names and no Co-Authored-By lines in commits, code or docs. Push only when the owner asks.
- After every task: `.\.venv\Scripts\python.exe -m pytest -q tests` passes.
- **Every step marked [GOGGLES] needs the owner's yes at that moment**, takes at most 5 minutes of streaming a run, and ends with the goggles in the normal state of `CLAUDE.md` §2.9 (with our menu: `0x1c00` = 1, `init.svc.dji_glasses` = stopped).

## Settled while planning

- One reader at a time is ensured with `flock` on `head_rx.lock`, not the menu's claim file: the kernel frees it even after a crash.
- `head_on` holds `<boot_id> <pid>`. A marker from an earlier boot never blocks an install or uninstall; otherwise broken goggles files could not be repaired.
- After three restarts without data the reader reports "no data" and then tries once every 10 s, so that the text "trying again" is true.
- `head_start` is dropped by the app when the stream stops before anything picked it up.

## Review Focus

1. "Plug and play": `adb forward` accepts a connection even when nothing listens on the goggles. The app must stay at "Waiting for the goggles", never "On". Test in Task 6.
2. Streams longer than 71 minutes: the goggles' microsecond counter starts again at 0. Poses must keep flowing. Test in Task 6.
3. The PC sleeps or the cable is out for a while: the goggles switch the stream off after 3 s; when the PC is back, tracking goes on with the same center. Tests in Tasks 2 and 6.
4. Goggles with a reader that speaks another record version: `Install or update the goggles menu`, no wrong angles. Test in Task 6.
5. A wrong OpenTrack address typed in (`localhost:99999`): refused with a message, the old one stays, other settings are kept. Test in Task 7.

---

### Task 0: Workspace

- [ ] **Step 1:** Commit the spec and this plan on `dev` by path: `docs: design and plan for head tracking`.
- [ ] **Step 2:** `git worktree add C:\Development\OpenN3Display-head -b feat/head-tracking dev`. All later tasks work there. Give it a Python environment the way the other worktrees have one.
- [ ] **Step 3:** Run the full test suite there. Expected: all pass. Write down the count.

### Task 1: Go or no-go on the goggles [GOGGLES]

No product code. It answers what the design still assumes, with the test reader of 2026-12-27.

**Files:** only in `C:\Development\OpenN3Display-headtracking-research-2026-12\gate\`: `ht_gate.sh`, `RESULT.md`. Reuse `ht_probe.c`, `ht_t2.sh`, `t2_vendor.py`.

- [ ] **Step 1: Ask the owner.** Say what it needs: one temporary file in `/vendor`, one temporary line in `/data/dji/on_boot.sh`, two goggles restarts.
- [ ] **Step 2: Prepare.** Copy `on_boot.sh` to the PC first. Put `/vendor/odji_ht_probe` in place with `t2_vendor.py`. `ht_gate.sh` goes to `/data/dji/`; the added last line of `on_boot.sh` starts it in the background. It writes its context to a log, then waits for a file `ht_go` holding `SECONDS TAG` and runs `ht_t2.sh` with it.
- [ ] **Step 3: Restart, then start a PC stream and record 20 s, goggles lying still.** Expected: log says `u:r:start_dji_system:s0`, `start_rc=0`, about 2,000 messages, `stop_rc=0`, 0 dropped video frames.
- [ ] **Step 4: Three more 5 s recordings without moving the goggles.** Compare the last pose of each with the first of the next. Record `JUMP` = largest angle between them in degrees.
- [ ] **Step 5: Restart the goggles during a recording.** Afterwards count `0x00150032` lines written to `/blackbox/system/system.log` since that start. Record `SURVIVES_RESTART` = yes or no.
- [ ] **Step 6: Clean up.** Put `on_boot.sh` back and compare its SHA-256, remove `/vendor/odji_ht_probe`, `/data/dji/ht_gate.sh` and the test files, check `/vendor` is `ro`, bring the normal state back.
- [ ] **Step 7: Write `RESULT.md`.** If Step 3 failed: **stop here** and go to the owner (approach C in the spec). Nothing else is built.

### Task 2: The reader's rules, `n3_head.h`

**Files:**
- Create: `device/analog-sdr/n3_head.h`, `device/analog-sdr/test_n3_head.c`
- Modify: `tests/test_analog_native.py` (suite `head` in `test_native_replay`)

**Interfaces, produces** (no system calls, no globals; times are monotonic milliseconds):

```c
struct head_pose { uint32_t seq, us; float q[4]; };              /* q = w, x, y, z */
int  head_parse(const uint8_t *m, size_t n, struct head_pose *out);   /* 1 = good */
void head_record(uint8_t out[32], uint16_t kind, uint32_t counter, uint32_t us, const float q[4]);

enum head_act { HEAD_NONE, HEAD_START, HEAD_STOP, HEAD_EXIT };
struct head_ctl;                                                  /* defined in the header */
void head_ctl_init(struct head_ctl *c, int64_t now);
void head_ctl_pc(struct head_ctl *c, int64_t now, int connected); /* a PC came or left */
void head_ctl_ping(struct head_ctl *c, int64_t now);              /* a byte from the PC */
void head_ctl_msg(struct head_ctl *c, int64_t now);               /* a good pose arrived */
void head_ctl_done(struct head_ctl *c, int64_t now, enum head_act cmd, int ok); /* start or stop finished */
enum head_act head_ctl_tick(struct head_ctl *c, int64_t now, int *status);      /* status: -1 or a code to send */
int64_t head_stop_wait(int attempt);                              /* pause after failed stop number `attempt` (from 1) */
```

`head_parse` checks: length 50; bytes 0 to 3 `21 12 ad de`; bytes 16 to 19 `32 00 15 00`; u32 at 20 = 26; four finite floats at 24; squared length 0.98 to 1.02. `seq` is the u32 at 12, `us` the u32 at 40.

- [ ] **Step 1: Write the failing tests** in `test_n3_head.c`, using this recorded message as `GOOD`:
  `21 12 ad de 00 00 03 1e 07 1c 00 00 2e 12 00 00 32 00 15 00 1a 00 00 00 70 ad 00 3f be b1 87 be 5d e1 46 be a2 b3 4c bf 5e c3 8b 6a 00 00 00 00 64 00`

```c
/* parse */
assert(head_parse(GOOD, 50, &p) && p.seq == 4654 && p.us == 0x6a8bc35e);
assert(!head_parse(GOOD, 49, &p));
assert(!head_parse(with(GOOD, 16, 0x31), 50, &p));   /* another command */
assert(!head_parse(with_float(GOOD, 24, NAN), 50, &p));
assert(!head_parse(with_float(GOOD, 24, 1.0f), 50, &p)); /* not a unit quaternion */
/* record: 32 bytes, "N3HT", 1, kind, counter, us, q */
/* control: nothing is started without a PC */
init(0);            assert(tick(9999) == HEAD_NONE && tick(10000) == HEAD_EXIT);
init(0); pc(5, 1);  assert(tick(5) == HEAD_START);
/* PC silent for 3 s, e.g. asleep; it may come back within 10 s */
running_at(1000); ping(1000); msg(3900); assert(tick(3999) == HEAD_NONE && tick(4000) == HEAD_STOP); /* msg: poses still come */
done(4100, HEAD_STOP, 1); pc(9000, 1); assert(tick(9000) == HEAD_START);
/* connection closed: stop at once, exit 10 s later */
running_at(1000); pc(1500, 0); assert(tick(1500) == HEAD_STOP);
done(1600, HEAD_STOP, 1); assert(tick(11499) == HEAD_NONE && tick(11500) == HEAD_EXIT);
/* a PC that leaves while the start is still under way: the stop follows the start */
init(0); pc(0, 1); tick(0); pc(100, 0); assert(tick(100) == HEAD_NONE);
done(300, HEAD_START, 1); assert(tick(300) == HEAD_STOP);
/* no data: HEAD_START again after 2 s without a message, 3 times, then status 2, then every 10 s */
/* a message in between sets the count back to 0 */
/* start refused (ok = 0) 3 times: status 3 */
/* stop pauses */
assert(head_stop_wait(1) == 1000 && head_stop_wait(2) == 1000);
assert(head_stop_wait(3) == 10000 && head_stop_wait(8) == 10000 && head_stop_wait(9) == 60000);
```

  Write the commented lines as assertions of the same kind. The test keeps feeding `ping` every second where a PC is meant to be alive.
- [ ] **Step 2:** `pytest -q tests/test_analog_native.py -k head` → fails, header missing.
- [ ] **Step 3:** Write `n3_head.h`. At most one command is under way: `tick` returns no command between `HEAD_START`/`HEAD_STOP` and its `head_ctl_done`.
- [ ] **Step 4:** Same command → passes. Also with `N3_TEST_CFLAGS` as in `ci.yml` where the compiler supports it.
- [ ] **Step 5:** Commit `goggles: rules of the head tracking reader`.

### Task 3: The reader program and its place in the bundle

**Files:**
- Create: `device/analog-sdr/n3_head_rx.c`, `tests/test_head_rx.py`, `device/prebuilt/analog/n3_head_rx`
- Modify: `device/analog-sdr/build_userspace.ps1` (build, strip, `$stampBody` list, allowed-change pattern), `device/prebuilt/analog/SHA256SUMS.txt`, `n3_analog_launcher.sh:136` (`STAMPED_BINS`), `src/openn3display/analog.py:59` (`MENU_BINARIES["n3_head_rx"] = "odji_n3_head_rx"`), `src/openn3display/bundle.py:22` (`ANALOG_FILES`, right after `n3_lk_load`; `CORE_FILES` stays the first 11), `tests/test_manifest_integrity.py:31`, `.github/workflows/release.yml:153`, `.github/workflows/ci.yml` (run `tests/test_head_rx.py` in the Linux job at line 54), `src/openn3display/diagnostics.py` (add `head_rx.log`), `THIRD_PARTY_NOTICES.md`

**Interfaces:**
- Consumes: everything from Task 2.
- Produces: `/vendor/odji_n3_head_rx` (serve) and `/vendor/odji_n3_head_rx --stop` (only send the stop until answered). Files in `/data/local/tmp/odji`: `head_on`, `head_stop`, `head_rx.lock`, `head_rx.log`. Compile-time defaults that tests override with `-D`: `HEAD_DIR`, `HEAD_CTRL`, `HEAD_BUS "/duss/mb/0x1e03"`, `HEAD_PORT 5573`.

**How the program is put together:**
- Parent and worker. The parent takes the `flock`, forks the worker, ignores SIGHUP, passes SIGTERM on and waits. When the worker is gone and `head_on` still holds the parent's pid, it releases the lock and repeats the stop with the pauses of `head_stop_wait`. It ends when the stop is answered or `head_on` names somebody else. The worker gets SIGTERM when the parent dies (`PR_SET_PDEATHSIG`).
- Worker: one `poll` loop at most 100 ms long over the listening socket, the PC, and the datagram socket. Commands run in a child process that is killed after 4 s, so poses keep flowing. Before a stop at exit it tries 3 times, 1 s apart.
- Order of a start: bind the datagram address, write `head_on`, send the start. Address in use: status 1, no start, no marker. After an answered stop: remove `head_on`, close the datagram socket.
- To the PC: `TCP_NODELAY`, `SO_SNDBUF` 4096, never blocking. When a record was only partly sent, its rest goes first and newer poses are dropped until it is out.
- Every 0.5 s: if `head_stop` exists, send the stop, remove `head_on` and `head_stop`, exit.
- Log: one line for each start, stop, connection and error, none for a pose.

- [ ] **Step 1: Write the failing tests** `tests/test_head_rx.py`. They compile the program with `-D` values for a temp folder, a free port and a test address, and use a stand-in for `dji_mb_ctrl`: a script that appends its last argument to `ctrl.log` and exits with the code in `ctrl.rc`. Skipped on Windows (no `fork`); they run in GitHub's Linux job.

```python
def test_poses_arrive_and_the_stream_stops_when_the_pc_leaves(rx): ...
    # ready status, then 50 sent datagrams → 50 pose records with the same counters
    # close → ctrl.log == ["0100000000", "0000000000"], head_on gone
def test_nothing_is_started_without_a_pc(rx): ...            # ctrl.log missing
def test_a_silent_pc_counts_as_gone_after_3_s(rx): ...
def test_a_new_pc_replaces_the_old_one(rx): ...              # one start only, old socket closed
def test_an_address_in_use_is_reported_as_busy(rx): ...      # status 1, ctrl.log missing, no head_on
def test_a_killed_worker_is_followed_by_a_stop(rx): ...      # SIGKILL the child
def test_a_killed_parent_is_followed_by_a_stop(rx): ...      # SIGKILL the parent
def test_head_stop_ends_it(rx): ...                          # within 2 s: stop sent, both files gone, no process
def test_an_unanswered_stop_is_repeated_and_leaves_the_marker(rx): ...  # ctrl.rc=1 → 3 stops, head_on stays; ctrl.rc=0 → gone
def test_a_second_reader_leaves_at_once(rx): ...
def test_stop_mode_clears_a_marker_nobody_owns(rx): ...
def test_a_pc_that_does_not_read_gets_new_poses_not_old_ones(rx): ...  # 5 s of poses unread, then the last record's counter is within 200 of the newest
```

- [ ] **Step 2:** Update the list tests first (`test_wave4_lifecycle.py:474,487,519`, `test_manifest_integrity.py`): they take their names from `MENU_BINARIES`, so adding the entry makes them fail until the build script, launcher and checksums follow.
- [ ] **Step 3:** Write `n3_head_rx.c` and the build step (`-O2 -Wall -Wextra`, same NDK compiler as `n3_lk_load`). Add its line to `SHA256SUMS.txt` by hand once, then run `build_userspace.ps1`.
- [ ] **Step 4:** Full suite on the PC → passes. `test_older_menu_asks_for_an_update` must show that a menu without the reader is "older", not "damaged"; add that case to `tests/test_bundle.py`.
- [ ] **Step 5: [GOGGLES], no `/vendor` write.** The owner's PC has no Linux, so the Linux tests first run on GitHub after a push. Until then this step is their stand-in. Build a copy with the stand-in, a test address and port 5574, push it to `/data/local/tmp/odji/headtest/` and run it as `su`. Check with a small PC script: poses arrive, close, 3 s silence, killed worker, killed parent, `head_stop`. Remove the folder.
- [ ] **Step 6:** Commit `goggles: head tracking reader, installed with the menu`.

### Task 4: Starting and stopping it on the goggles

**Files:**
- Modify: `device/analog-sdr/n3_menu_supervisor.sh`, `device/analog-sdr/n3_analog_launcher.sh`, their copies in `device/prebuilt/analog/`
- Test: `tests/test_head_scripts.py` (use `_func`, `_read`, `_run_sh` from `test_wave4_lifecycle.py`)

**Interfaces:**
- Consumes: `/vendor/odji_n3_head_rx [--stop]`, the files of Task 3.
- Produces: request file `head_start`, answered within 5 s by its removal; shell functions `head_tick`, `head_alive` (supervisor) and `end_head_reader` (launcher).

Rules:
- `head_tick` runs in every pass of the helper's loop. In the main loop it runs only when the context is `start_dji_system` **and** there is no `menu_helper.pid`. The `su` supervisor never calls it.
- `head_start` present: remove it, start the reader in the background, output to `head_rx.log`. Reader file missing: remove the request and log it.
- Else `head_on` present and `head_alive` false: start `--stop` in the background.
- `head_alive`: the marker's boot id is this boot's and `kill -0` on its pid works. If `/proc/<pid>/comm` can be read, it must be `odji_n3_head_rx`. Only shell builtins here: it runs four times a second.
- At its start the cold-boot supervisor removes a leftover `head_start` and `head_stop`, never `head_on`.
- `end_head_reader` in the launcher: nothing to do without `head_on`. Otherwise create `head_stop`, wait up to 5 s for `head_on` to go, remove `head_stop`. If it stays: one line starting `WARN:` (the PC reads `ERROR:` as a failed start) and go on. Called in the shared `start|start-menu|synth|synth-menu|scan` block, after the "already active" checks.

- [ ] **Step 1: Write the failing tests:**

```python
def test_a_request_starts_one_reader_and_is_removed(tmp_path): ...
def test_a_request_without_the_reader_file_is_dropped(tmp_path): ...
def test_a_marker_without_a_living_reader_gets_a_stop(tmp_path): ...
def test_a_marker_from_another_boot_gets_a_stop(tmp_path): ...
def test_a_living_reader_is_left_alone(tmp_path): ...
def test_the_su_supervisor_never_touches_the_reader(tmp_path): ...
def test_the_cold_boot_supervisor_leaves_it_to_a_helper(tmp_path): ...
def test_analog_waits_for_the_stop(tmp_path): ...               # marker goes after 1 s → no WARN
def test_analog_starts_anyway_after_5_s(tmp_path): ...          # WARN, no ERROR, exit code 0
def test_analog_without_a_marker_loses_no_time(tmp_path): ...   # no sleep called
```

- [ ] **Step 2:** Run them → fail. **Step 3:** Write the functions, run `build_userspace.ps1` to sync the copies. **Step 4:** Full suite → passes.
- [ ] **Step 5:** Commit `goggles: the menu's helper starts and clears the head tracking reader`.

### Task 5: The app talks to the reader's files

**Files:**
- Modify: `src/openn3display/device.py`, `src/openn3display/analog.py` (`_change_menu:571`, `uninstall_everything:786`)
- Test: `tests/test_head_device.py`, `tests/test_wave1_hardening.py` or the file that already covers `_change_menu`

**Interfaces, produces** (methods of `DeviceController`):

```python
HEAD_PORT = 5573
HEAD_USB_PORT = 15573  # the PC's end for "Plug and play"; adb takes 5573 there for an emulator
def start_head_reader(self) -> Literal["ok", "no_reader", "restart"]
    # no /vendor/odji_n3_head_rx → "no_reader". Else remove head_stop, write head_start,
    # wait up to 5 s for it to go. Still there → remove it, "restart".
def cancel_head_start(self) -> None          # remove a request nobody picked up
def head_stream_on(self) -> bool             # head_on exists and is from this boot
def stop_head_reader(self) -> bool           # True: off. Writes head_stop, waits up to 5 s for head_on, removes head_stop
```

- `_change_menu`: after `menu_preflight`, before anything is stopped: `stop_head_reader()`. False → return `(False, "The head tracking stream on the goggles didn't stop. Restart the goggles, then try again.")`.
- `uninstall_everything`: the same check right after the scan, with `Nothing was removed.` in front.

- [ ] **Step 1: Write the failing tests** with `FakeGoggles`: each return value of `start_head_reader`; a marker of an earlier boot does not count in `head_stream_on` and `stop_head_reader`; `_change_menu` and `uninstall_everything` do nothing at all when the stop fails (no `/vendor` window opened, `head_on` still there); without a marker neither takes longer.
- [ ] **Step 2:** Run → fail. **Step 3:** Implement. **Step 4:** Full suite → passes.
- [ ] **Step 5:** Commit `app: start and stop the head tracking reader`.

### Task 6: Poses to OpenTrack, `head_tracker.py`

**Files:**
- Create: `src/openn3display/head_tracker.py`, `tests/test_head_tracker.py`, `tests/data/head_move.bin`
- Delete: `src/openn3display/headtracking.py`, `tools/read_headtracking.py`, `tests/test_headtracking.py`
- Modify: `src/openn3display/config.py`

Carried over by hand from `Fotograf38/OpenN3Display` commit `c9acc0edc6011c17097af82c0b57f9943d810251` (GPL-3.0-or-later): sender, recentre, states, settings. Saved copy: `C:\Development\OpenN3Display-headtracking-research-2026-12\fork-c9acc0e\`. The file header names the source; the commit message names Fotograf38.

**Interfaces, produces:**

```python
HeadState = Literal["", "waiting", "on", "lost", "busy", "restart", "no_reader", "no_address"]

def angles(w: float, x: float, y: float, z: float) -> tuple[float, float, float]
    # yaw   = atan2(2(wz + xy), 1 - 2(yy + zz)), right is positive
    # pitch = asin(2(wy - zx)), clamped, up is positive
    # roll  = atan2(2(wx + yz), 1 - 2(xx + yy)), right ear is positive     all in degrees

class HeadView:                       # no sockets, no threads of its own; safe to call from two threads
    def __init__(self, flips: tuple[bool, bool, bool]) -> None
    def update(self, w, x, y, z) -> tuple[float, float, float]   # centered, wrapped to ±180, flips applied
    def recenter(self) -> None
    def flip(self, axis: Literal["yaw", "pitch", "roll"], on: bool) -> None

class HeadTracker:
    def __init__(self, cfg: StreamConfig, prepare: Callable[[], str],
                 on_log: Callable[[str], None], on_state: Callable[[HeadState, int], None]) -> None
    def start(self) -> None
    def stop(self) -> None            # returns within 2 s, also while connecting or in prepare
    view: HeadView
```

- `StreamConfig` gets `head_tracking: bool = False`, `head_host: str = "127.0.0.1"`, `head_port: int = 4242`, `head_invert_yaw/pitch/roll: bool = False`, checked like the fork does. No `head_smooth_ms`.
- `prepare` is called before each connection attempt and returns `ok`, `no_reader` or `restart`; anything but `ok` becomes the state. Attempts are 1 s apart. `no_reader` ends the thread.
- One thread: connect to `cfg.effective_host()` port 5573 (15573 for "Plug and play"), send a byte every second, take the **newest** pose in what arrived, send it to OpenTrack at once.
- The state becomes `on` only with a pose, never with a connection. No pose for 1 s: `lost`, nothing is sent. Status 1 → `busy`, 2 and 3 → `lost`, 3 also one log line. Wrong magic or version → `no_reader`.
- `on_state` gets the state and the poses of the last second; while `on` it is called once a second.
- The view lives as long as the tracker, so a reconnect keeps the center.
- Every angle is shown as it is. The rule that held yaw and roll above 80 degrees of pitch is out: measured on the whole recording, the rule itself made jumps of up to 138 degrees, without it the largest step between two poses is 15.1.
- OpenTrack's address can't be found: `no_address`, the goggles are not asked, and the lookup is tried again every second.
- A pose came on this connection, no status 1, 2 or 3 since, and then nothing at all for 40 s: connect again. The reader itself needs up to 32 s before it reports missing data, and a new connection starts its count again.
- A pose that is not finite or not of unit length is left out. `cfg.port` 5573 or 15573 is refused: it would be the video receiver.
- Each problem is logged once until it works again.

- [ ] **Step 1: Make the test data.** `head_move.bin`: every 5th 50-byte message of `move.bin` from the research folder, without the time stamps (1,240 messages, 62,000 bytes). Head movements only, nothing personal in it.
- [ ] **Step 2: Write the failing tests:**

```python
@pytest.mark.parametrize("i, want", [(40, (-118.50, -38.57, 4.53)), (290, (-166.27, -6.37, 3.02)),
                                     (430, (-32.09, -3.75, -2.45)), (570, (-107.69, 19.55, -2.12))])
def test_angles_of_the_recording(i, want): ...                  # within 0.01 degree
def test_turning_right_and_looking_up_are_positive(): ...       # 290 → 430: yaw rises; 430 → 570: pitch rises
def test_first_pose_is_straight_ahead(): ...
def test_center_across_180_degrees(): ...                       # center 170, then -170 → +20
def test_center_levels_all_three_angles(): ...
def test_flips_work_while_running(): ...
def test_packet_is_what_opentrack_reads(): ...                  # <6d>: 0, 0, 0, yaw, pitch, -roll
def test_every_pose_of_the_recording_is_shown_as_it_is(): ...  # angles(q) minus the center, wrapped, for every pose
# with a small fake reader on a real local socket:
def test_a_connection_without_data_is_not_on(): ...             # accepts, then closes, as adb forward does
def test_only_the_newest_pose_of_a_burst_is_sent(): ...
def test_the_counter_and_clock_may_start_over(): ...            # us 0xFFFFFFF0 → 5, seq too
def test_a_reconnect_keeps_the_center(): ...
def test_no_pose_for_a_second_is_lost_and_sends_nothing(): ...
def test_another_version_asks_for_the_goggles_menu(): ...
def test_busy_and_no_data_are_told_apart(): ...
def test_stop_is_quick_while_prepare_hangs(): ...
```

- [ ] **Step 3:** Run → fail. **Step 4:** Implement; delete the three old files. **Step 5:** Full suite → passes.
- [ ] **Step 6: Only if Task 1 found `JUMP` over 2 degrees:** the first pose after a reconnect sets the center so that the angles go on from the last ones sent. Test: two connections with a 30 degree offset between them give no step.
- [ ] **Step 7:** Commit `app: head movement goes to OpenTrack`, with a line that parts come from Fotograf38.

### Task 7: Stream page, shortcut and command line

**Files:**
- Modify: `src/openn3display/app.py`, `src/openn3display/flow.py`, `src/openn3display/ui/pages.py`, `src/openn3display/hotkey.py` (`VK_HOME = 0x24`), `src/openn3display/cli.py`
- Test: `tests/test_head_app.py` (with `headless_app`), `tests/test_window.py`, `tests/test_flow.py`, `tests/test_config.py`

**Interfaces:**
- Consumes: Tasks 5 and 6.
- Produces: `Model.head: HeadState = ""`, `Model.head_rate: int = 0`; `flow.head_text(m: Model) -> str`; app methods `_start_head_tracking(cfg, dev)`, `_stop_head_tracking(dev)`, `_on_center_head()`, `_flip_head(axis, on)`; page actions `center_head`.

Texts of `head_text`, exact:

| State | Text |
|---|---|
| `""` | `Off` |
| `waiting` | `Waiting for the goggles` |
| `on` | `On, 100 a second` (the measured number) |
| `lost` | `No data, trying again` |
| `busy` | `Used by DJI's player` |
| `restart` | `Restart the goggles` |
| `no_reader` | `Install or update the goggles menu` |
| `no_address` | `Can't find OpenTrack's address` |

Behaviour:
- Settings card, under the battery switch: `Head tracking`, `Sends your head movement to OpenTrack. Ctrl+Alt+Home centers the view.` With the switch on, below it: `Turn around:` with `left/right`, `up/down`, `tilt`, and `OpenTrack at` with the address. When the goggles were read and have no reader file, the second line is `Needs the goggles menu. Install or update it on the Analog page.`
- Live panel: a line `Head tracking` with the text above; the **Center** button and the three flips are shown while head tracking runs.
- `_start_head_tracking` runs on the stream's thread after the worker is live and only creates the tracker. Its `prepare` calls `start_head_reader()` and, for "Plug and play", `setup_usb_forward(15573, 5573)`. Any exception is logged and the stream goes on.
- `_stop_head_tracking` runs before `restore_stock_ui`: shortcut back, `tracker.stop()`, `cancel_head_start()`, forward removed.
- 60 s after the stream, only if head tracking ran and no new stream runs: `head_stream_on()` on a worker thread. True → notice on the Stream page: `Restart the goggles`, `The head tracking stream on the goggles didn't switch off. A restart ends it.` No answer is not "off": the app asks again as soon as the goggles answer.
- `_flip_head` saves the setting and works in every state; all other settings stay locked while streaming. The address is saved in every state too, but it is only read when a stream starts.
- The app has no text field yet: use a `tk.Entry` in the theme's colours. The address is saved on Enter, when the user goes to something else in the window, at a stream start and on closing. Another program in front changes nothing. A wrong one: the existing notice `Couldn't save this setting`, and the field shows the saved one again.
- Shortcut taken: log line `Ctrl+Alt+Home doesn't work now: another program uses it. The Center button still works.`
- `stream` gets `--headtrack/--no-headtrack`, `--opentrack HOST:PORT`, `--invert-yaw`, `--invert-pitch`, `--invert-roll` (each also with `--no-`). They count for this run and are not saved. State changes are printed.

- [ ] **Step 1: Write the failing tests:**

```python
def test_every_state_has_its_text(): ...                        # the table above
def test_the_stream_runs_when_head_tracking_fails(): ...         # tracker raises → AppState.STREAMING, log line
def test_off_means_no_command_to_the_goggles(): ...              # no start_head_reader call, no forward
def test_stopping_ends_head_tracking_before_the_dji_screen(): ...# order of calls
def test_a_stop_during_the_start_leaves_no_request(): ...
def test_plug_and_play_forwards_its_own_port_and_removes_it(): ...
def test_a_flip_works_during_a_stream_and_is_saved(): ...
def test_other_settings_stay_locked_during_a_stream(): ...
def test_a_wrong_address_keeps_the_old_one(): ...                # "localhost:99999"
def test_settings_of_v070_load_with_head_tracking_off(): ...
def test_a_taken_shortcut_is_logged_and_the_button_works(): ...
def test_a_stream_left_on_is_reported_after_a_minute(): ...
def test_cli_options_reach_the_tracker_and_are_not_saved(): ...
```

- [ ] **Step 2:** Run → fail. **Step 3:** Implement. **Step 4:** Full suite → passes.
- [ ] **Step 5: Look at it.** Start the app, take pictures of the Stream page with the switch off and on, at the smallest window size, and of the live panel with a fake tracker. Send them to the owner.
- [ ] **Step 6:** Commit `app: head tracking on the Stream page`.

### Task 8: Review before anything is installed

- [ ] **Step 1:** A fresh reviewer reads the whole branch against the spec, first of all the stop guarantee, `n3_head_rx.c` and the two scripts: they will run with DJI's rights.
- [ ] **Step 2:** Fix what is real, each with a test. Rebuild with `build_userspace.ps1`. Full suite → passes.

### Task 9: Install and prove it on the goggles [GOGGLES]

**Files:** results in `C:\Development\OpenN3Display-headtracking-research-2026-12\RESULTS.md`

- [ ] **Step 1:** Full suite, then ask the owner for the menu update on the goggles. It uses the app's normal **Update**: fresh compatibility check, verified backup, battery at least 40 %.
- [ ] **Step 2: Right after the install, without a restart** (helper, `dji_services`): stream with head tracking, 1 minute. Expected: `On, 100 a second`, `ctx` in the log is `dji_services`.
- [ ] **Step 3: After a goggles restart** (`start_dji_system`): 5 minutes, "Fast" connection, then 1 minute "Plug and play". Expected: 100 a second, 0 missing poses, dropped video frames no higher than in a 5 minute run with head tracking off, stream start not slower by more than 0.5 s.

  The panel shows only a rounded rate, and a second client would take the app's place. So missing poses are counted with this script, `missing.py` in the research folder, outside the product. It runs the normal `stream` command and counts jumps of DJI's counter in what `HeadTracker._take` gets, so it finds losses on DJI's side and at the reader's socket together. The count starts again with each connection. `not passed on` in the last line of `head_rx.log` tells the two apart.

```python
import sys

sys.path.insert(0, r"C:\Development\OpenN3Display-head\src")
from openn3display import cli, head_tracker

tracker = head_tracker.HeadTracker
follow, take = tracker._follow, tracker._take
last, got, missing = None, 0, 0


def new_connection(self, out):
    global last
    last = None
    return follow(self, out)


def count(self, out, data):
    global last, got, missing
    whole = len(data) // 32 * 32
    for _, _, kind, counter, *_ in head_tracker._RECORD.iter_unpack(data[:whole]):
        if kind == head_tracker._POSE:
            if last is not None and counter > last:  # smaller: DJI's stream was started again
                missing += counter - last - 1
            last, got = counter, got + 1
    return take(self, out, data)


tracker._follow, tracker._take = new_connection, count
try:
    code = cli.main(["stream", "--headtrack", "--duration", "300", *sys.argv[1:]])
finally:
    print(f"{got} poses, {missing} missing")
sys.exit(code)
```

- [ ] **Step 4: Stop guarantee.**
  - **First, without a stream: what does `dji_mb_ctrl` return when DJI refuses a command?** In `dji_services` (`run_in_dji_services`): `/system/bin/dji_mb_ctrl -S test -R diag -g 28 -t 6 -s 0x15 -c 0x51 010b`, which was answered with `03` (refused) without a drone, with its output and `rc=$?` written to a file in `/data/local/tmp/odji/`. Measured 2026-12-28: exit code 0 also for the refused command, with `Resp message, len = 1, data:` and `03` in the output, `00` for a stop that was done. So the reader takes a command as answered only with exit code 0 and `00` in the answer; then Step 7.
  - **The normal cases:** Stop button; app killed in Task Manager; cable pulled; Analog started right after a stream; menu update right after a stream. After each: `head_on` gone and still gone after 30 s, and no new `0x00150032` line in `system.log`. Start counting these lines 1 s after `head_on` has gone: a message still on its way when the reader closes its address may leave a few, and they say nothing about the stop.
  - **The three kills:** worker, parent, both. `adb shell` (`su`) may signal the reader in neither context, so they are sent from `dji_services` with `run_in_dji_services`. That call restarts the ADB server, so stream over "Fast". Read both numbers first: the parent's is the second word of `head_on`, the worker's is the `[pid]` of the last `PC connected` line in `head_rx.log`.
    - Right after an install (the state of Step 2, so before the restart of Step 3) the reader runs in `dji_services`: `kill -9`.
    - After a power-on it runs in `start_dji_system`, where the policy allows `dji_services` plain signals but no `SIGKILL`: `kill -USR1`. The program doesn't handle it, so it ends at once. Not `-SEGV`: that would start a crash dump first.
    - Expected for worker or parent while the app streams: a line `stop: exit 0, answer 00` in `head_rx.log`, then `head_on` with a **new** number, because the app asks for a reader again about 1 s later, and the panel goes back to `On`. A `head_on` that is there again is no failure here.
    - Both killed: the app must not come back, or its new request hides what is tested. Kill the app in the same moment, or use a small client that doesn't reconnect. Only then does the DJI-side loop (the helper right after an install, the supervisor after a power-on) find `head_on` without a reader and run `--stop`. Expected: `Head tracking was left on without a reader; stopping it` in the menu's log, `stop: exit 0, answer 00`, and `head_on` goes and stays away.
- [ ] **Step 5: Drift and axes.** One minute lying still: degrees a minute for yaw, pitch and roll. Then, with OpenTrack's own view on screen: right, up, right ear down. Wrong direction → fix the sign in `angles` or the packet, not with a flip setting.
- [ ] **Step 6: A real game.** The owner picks one that OpenTrack supports. Check Center from inside the game, a flip while it runs, and film a head turn beside the picture for the delay.
- [ ] **Step 7:** Anything changed in `n3_head_rx.c` or a script during this task: rebuild, install, and repeat Steps 2 and 4.
- [ ] **Step 8:** One Analog session, then the normal state. Write `RESULTS.md` with what was measured, what not, and the pictures.

### Task 10: Documents and handover

**Files:** `README.md` (feature, short setup, credit for Fotograf38), `docs/HEAD_TRACKING.md` (new: install OpenTrack, choose "UDP over network" with port 4242, center, flips, what each text means), `docs/HARDWARE_AND_HEADTRACKING.md` and `docs/HEADTRACKING_PRELOG.md` (the working source; the old route stays as history with NatasFX's credit), `docs/SAFETY.md` (the stream is never left on, and why), `docs/AGENT_KT.md`, `docs/REFERENCES.md`, `CLAUDE.md` (component table), `CHANGELOG.md` (`Unreleased`), `.claude/skills/n3-build-release/SKILL.md` (binary list)

- [ ] **Step 1:** Write them. Each claim carries `[LIVE]`, `[OFFLINE]` or "not tested". Not tested, said plainly: a linked drone, straight after an O4 link, other firmware, a second N3.
- [ ] **Step 2:** `rg -n "headtracking.py|read_headtracking|iter_samples" --glob '!docs/superpowers/**' --glob '!CHANGELOG.md'` finds nothing that points to the deleted files, except the history notes.
- [ ] **Step 3:** Full suite, commit `docs: head tracking`.
- [ ] **Step 4:** Portable build (`.\build_exe.ps1 -Portable`); the ZIP holds `n3_head_rx`.
- [ ] **Step 5:** Tell the owner what was proven and what not. Push, pull request and release only on their word.
