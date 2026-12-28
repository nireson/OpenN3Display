# Head tracking for PC games: design

Date: 2026-12-27. Status: approved by the owner on 2026-12-27, built and measured on one N3 on 2026-12-28. Results and what is still open: `docs/HARDWARE_AND_HEADTRACKING.md` §5.4 and `docs/AGENT_KT.md` §7, item 19.

## What and why

While the goggles show the PC picture, turning your head turns the view in a PC game or simulator.
The owner's words: "completely integrating head tracking into our app and goggles", for **PC games** first.

What the user sees: a **Head tracking** switch on the Stream page. With it on, the stream starts as
always, the live panel says `Head tracking  On, 100 a second`, and the game follows the head through
OpenTrack. `Ctrl+Alt+Home` makes the current direction straight ahead.

### Goals

- Head movement reaches OpenTrack at 100 poses a second while the PC picture runs.
- It starts and stops with the stream. No extra step on the goggles.
- It never harms the picture: any head tracking fault leaves the stream running.
- The goggles' orientation stream is always switched off again.

### Not part of this

- Analog flying with a pan/tilt camera, or moving a picture inside the goggles.
- Head tracking without a PC stream.
- The slower flight-log source (GFLY). It adds about 80 ms.
- Position (leaning). The goggles report rotation only.
- Shipping or installing OpenTrack. The user installs it; we explain how.

### Failures even if it "works"

- A stream that starts slower or drops frames because of head tracking.
- An orientation stream left on. Without a listener it writes about 300 error lines a second to `/blackbox`.
- A `/vendor` write for people who only stream.

## What we know

| Fact | Label |
|---|---|
| `dji_mb_ctrl -S test -R diag -g 25 -t 2 -s 0x15 -c 0x31` with `0100000000` starts the stream and `0000000000` stops it; the answer is `00` | [LIVE] owner's N3, 01.00.0900, 2026-12-27 |
| `dji_mb_ctrl` gives exit code 0 for a refused command too. Only the answer it prints tells: `Resp message, len = 1, data:`, then `00` for done or `03` for refused | [LIVE] same, 2026-12-28 |
| It works during our PC stream with `dji_glasses` stopped and no drone | [LIVE] same |
| `dji_media_server` passes the messages to `@/duss/mb/0x1e03`, a plain local datagram address that nobody uses in PC mode | [LIVE] same |
| 38,032 messages in 380 s: 100.0 a second, 0 missing, longest gap 34 ms once, 0 video frames dropped | [LIVE] same |
| One datagram is 50 bytes: a 24 byte header, then `w x y z` (float32), microseconds (u32), 0 (u32), rate 100 (u16) | [LIVE] same |
| Yaw to the right and pitch up are positive | [LIVE] same |
| Roll to the right ear is positive | [LIVE] 2026-12-28: the left ear down was held at -51 degrees, and OpenTrack's preview followed the right ear down |
| `adb shell` (`su`) can't use DJI's message bus | [LIVE] same |
| After a cold boot the menu supervisor runs as `start_dji_system`; the saved policy lets it run `/vendor` files, use the message bus and open a TCP port | [LIVE] owner's N3, 2026-12-28, after a power-on |

Recordings and scripts: `C:\Development\OpenN3Display-headtracking-research-2026-12`.

## Approaches

| | A: reader installed with the goggles menu | B: flight log over ADB | C: start the reader through the USB helper each time |
|---|---|---|---|
| Delay added | about none | about 80 ms, in bursts | about none |
| Goggles install | one more small file with the menu | none | one more small file |
| Each stream start | a request file | an ADB command | needs OpenDJI's USB helper, restarts ADB |
| Work | goggles program and PC side | mostly written in a fork | as A, with a fragile start |

**Picked: A**, recommended and approved in chat on 2026-12-27. B adds the delay the owner wants to
avoid. C would make every stream start depend on the USB helper.

## How it works

```
motion chip -> dji_media_server -> [n3_head_rx] --TCP 5573--> app -> UDP 127.0.0.1:4242 -> OpenTrack -> game
                                    goggles                   PC
```

### 1. Goggles: `n3_head_rx`

A small C program, our own code, no DJI library. Installed as `/vendor/odji_n3_head_rx`.

- **Listens** on TCP 5573 for one PC at a time. A new connection replaces the old one, as on 5572.
- **Starts the orientation stream only while a PC is connected.** Order: bind `0x1e03`, then send the
  start. If the address is taken, it says "busy" to the PC and doesn't start.
- **Checks every message:** length 50, id `0x15/0x32`, finite numbers, unit quaternion. Others are counted and dropped.
- **Sends the newest pose at once.** If the connection is slow it drops old poses and never queues them.
- **Restarts** the orientation stream after 2 s without a message. After 3 restarts in a row without data it reports "no data" and then
  tries once every 10 s. A refused start follows the same rhythm: 3 tries, then "start refused", then every 10 s. One rule for both,
  because the app says `No data, trying again` in both cases and that must stay true.
- **Runs at normal priority.** It writes no log line per message.

Records to the PC are 32 bytes, little-endian: magic `N3HT`, u16 version (1), u16 kind (1 pose, 2 status),
u32 counter, u32 microseconds, then four float32 `w x y z`. In a status record the counter field holds the code:
0 ready, 1 busy, 2 no data, 3 start refused.

The PC sends one byte every second. After 3 s without one, the PC counts as gone.

### 2. The stop guarantee

A command counts as answered only with exit code 0 **and** `00` as the first byte of the answer.
The stop is sent, up to 3 times until it is answered, in each of these cases:

| Case | Who sends the stop |
|---|---|
| Stream ends, PC app closes or crashes, cable pulled | `n3_head_rx`: connection closed, or 3 s of silence |
| `n3_head_rx` crashes or is killed | its parent process, which does nothing but wait and clean up |
| Both are gone | the DJI-side loop (see 3): it finds the marker file `head_on` with no living reader |
| Goggles restart | the same loop, at its start, if the marker is there |

`head_on` is written before the start and removed only after an answered stop. `n3_head_rx` exits
10 s after its last PC has left, so nothing stays behind.

**If the stop is not answered:** it is repeated in a background process every 10 s for a minute, then once a
minute until it is answered. The loop that starts Analog and the DJI screen never waits for it. The app says
`Restart the goggles` if the marker is still there a minute after the stream.

### 3. Goggles: starting it

Only a process with DJI's rights can start the reader, use the bus or see the reader. `n3_menu_supervisor.sh` already has
one in both situations, and the rule is the same as for `glasses_start`:

- right after an install: the **helper** (`dji_services`);
- after a power-on: the **supervisor** (`start_dji_system`), when there is no `menu_helper.pid`.

This is "the DJI-side loop" in this document. The `su` supervisor never touches the reader. So head tracking works right
after an install, and after every power-on if Persistent Root is on: that is what starts the supervisor. Without it the app says
`Restart the goggles`, and **Repair now** on the Analog page puts it right.

The app writes `/data/local/tmp/odji/head_start` after the receiver is up. The DJI-side loop removes it and starts
`/vendor/odji_n3_head_rx`, one instance only: the reader itself holds a `flock` on `head_rx.lock`, which the kernel frees even
after a crash. If `head_start` is still there after 5 s, nothing
is running that could start it: the app removes it and says `Restart the goggles`. It doesn't use the USB helper for this.

**Ending it from outside:** a file `head_stop` in the same folder. The reader looks for it every 0.5 s, sends the stop, removes
`head_on` and exits. These write it and wait up to 5 s for `head_on` to go:

| Who | If `head_on` stays |
|---|---|
| An Analog start, from the PC or the menu | Analog starts anyway, with a log entry; the repeated stop goes on |
| A menu install, update or removal | It doesn't begin, and says so |
| Uninstall everything | It asks for a goggles restart first, and keeps the folder with the marker |

A menu change or an uninstall also waits until the reader program has ended (`head_rx.lock` is free), and a menu change asks again right
before `/vendor` is opened, also for a rollback: an idle reader runs on from `/vendor` for up to 10 s, and deleting a running file can keep
`/vendor` from going back to read-only (not tried on goggles). A marker of an earlier boot holds nothing up, because a restart ends the stream.

### 4. Install

- The file joins `MENU_FILES`, so the existing transaction, checksums, rollback, Repair and Uninstall cover it. No new install button.
- The app doesn't look at the menu's version: an older menu that has a reader is good enough. The file alone is not enough, because the app
  of v0.7.0 leaves it behind and its menu never looks at `head_start`. So the menu's stamp (`/vendor/odji_analog.stamp`) must name
  `n3_head_rx` too, and before a start `n3_menu_supervisor.sh` on the goggles must know `head_start`. The version field in the records
  decides whether app and reader understand each other.
- No reader on the goggles: the switch says `Needs the goggles menu. Install or update it on the Analog page.` Streaming works as before.
- The build script, `device/prebuilt/analog/SHA256SUMS.txt`, `analog.stamp`, the packaging list and the ELF check get the new file.

### 5. PC: `head_tracker.py`

Taken from `Fotograf38/OpenN3Display`, branch `feat/headtracking` (GPL-3.0-or-later, 3 commits), with credit:
the OpenTrack sender, recentre, states, settings, switch, shortcut and CLI options. Pinned commit: `c9acc0edc6011c17097af82c0b57f9943d810251`.
It starts from 2026-12-22, so the parts are carried over by hand, with the author named in the commit, changelog and references. Changed or left out:

- **Source:** a TCP client for port 5573 replaces the flight-log reader. "Plug and play" uses `adb forward`, as for 5572,
  but from port 15573 on the PC: adb looks for emulators on the odd ports from 5555 to 5585 and would push our connection out (measured).
- **No smoothing.** Each pose goes to OpenTrack as it arrives. The replay code and its setting are left out.
- **Quaternion to angles** on the PC. Every angle is shown as it is, also near straight up and down. The planned rule that held yaw and roll
  above 80 degrees is out: measured on the whole recording, the rule itself made jumps of up to 138 degrees, and without it the
  largest step between two poses is 15.1.
- **No separate `headtrack` command.** `stream` gets `--headtrack` / `--no-headtrack`, `--opentrack HOST:PORT` and
  `--invert-yaw`, `--invert-pitch`, `--invert-roll`.

**Center** subtracts the current left/right, up/down and tilt angles, each on its own, so the way you hold your head at that moment is
straight ahead and level. The first pose of a stream does it once by itself. A reconnect or a reader restart keeps the center.

Rules kept from the fork: after 1 s without a pose nothing more is sent and
the state is "lost"; the packet is six doubles, `0 0 0 yaw pitch -roll`.

Settings (saved): `head_tracking` off, `head_host` 127.0.0.1, `head_port` 4242, `head_invert_yaw/pitch/roll` off.
The three flips and the address sit under the switch and show only when it is on. The switch and the address are set before
the stream, like every other stream setting. The **flips also work during a stream**, in the live panel, because a wrong direction
only shows in the running game; they change nothing on the goggles.

```
Head tracking                                             [ on ]
Sends your head movement to OpenTrack. Ctrl+Alt+Home centers the view.
   Turn around:  [ ] left/right   [ ] up/down   [ ] tilt
   OpenTrack at  127.0.0.1:4242
```

Live panel, one line: `Off`, `Waiting for the goggles`, `On, 100 a second`, `No data, trying again`,
`Used by DJI's player`, `Restart the goggles`, `Install or update the goggles menu` or `Can't find OpenTrack's address`, with a **Center** button and the three flips beside it while it is on.

The app can't tell whether OpenTrack is listening, so it never claims that it is.

### 6. Old code

`headtracking.py`, `tools/read_headtracking.py` and their tests decode a 6 byte message that nobody has captured.
They are removed; the research notes stay, with NatasFX's credit.

## When something fails

| Fault | What happens |
|---|---|
| Reader missing, doesn't start or is refused | Stream runs; the live line says why; one log entry |
| Connection lost | App tries again every second while the stream runs |
| Connection open, but nothing at all for 40 s after a pose | App connects again. The reader needs up to 32 s to report missing data by itself |
| No poses | Reader restarts the stream, then reports it; the game view stays where it was |
| Shortcut taken by another program | Said in the log; the **Center** button still works |

## Proof

**Offline**
- C tests of the real parser with bytes from the recordings: good, short, wrong id, not a unit quaternion.
- C tests of the stop guarantee with a stand-in for `dji_mb_ctrl`: PC gone, silence, reader killed, stop refused twice.
- Python tests with a recorded pose file: angles, signs, every pose shown as it is, recentre across 180 degrees, reconnect, settings, page states.
- Install, rollback and uninstall tests with the new file, also over an older menu.
- Full test suite.

**On goggles, in this order**
1. **First, before the rest is built:** after a cold boot, the supervisor (`start_dji_system`) starts a minimal reader, which gets
   100 messages a second and an answered stop. If this fails, stop and come back to the owner: approach C is the known fallback.
   The other case, the helper in `dji_services`, had the same rights in the test of 2026-12-27; it is run once more with the real reader.
   In the same session: stop and start with the goggles lying still. If the angles jump, a reader restart must keep the game's view by
   re-centering on the last sent angles.
   Result 2026-12-28: no jump (0.04 degrees over a 3 s pause), so this correction was not built.
2. Five minutes with the PC picture: 100 a second, no missing poses, dropped frames no higher than without head tracking.
3. Stop guarantee: app closed, app killed, cable pulled, reader killed, Analog started, menu updated. Each time no `0x00150032` error lines in the log afterwards.
4. One minute lying still: drift in degrees a minute. Then the three axes in OpenTrack, tilt above all.
5. One real game or simulator through OpenTrack, and a film of a head turn next to the picture for the delay.
6. An Analog session afterwards, and the goggles back in the normal state.

Not planned, and to be said in the release text: a linked drone, straight after an O4 link, other firmware, a second N3.

## Also changes

`docs/SAFETY.md` (never leave the orientation stream on), `HARDWARE_AND_HEADTRACKING.md` and `HEADTRACKING_PRELOG.md`
(the working source, no longer "paused"), `AGENT_KT.md`, `REFERENCES.md`, README, changelog, and a short OpenTrack setup guide.

## Calls made while writing, for the owner to check

- The reader comes with the goggles menu; there is no separate install choice for it.
- The flips and **Center** work during a stream; the switch and the address don't.
- **Center** also levels up/down and tilt, not only left/right.
- An unanswered stop never blocks Analog, but it blocks menu changes.
- The unused 6 byte decoder is removed.

## Left to the builder

File layout inside `device/`, the names of the C tests, the exact texts within the sense given here, and how the parent and child
of `n3_head_rx` talk to each other.
