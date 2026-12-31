<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# OpenDJI Integration Plan for OpenN3Display

**Baseline:** OpenN3Display `dev` (`d3a4887`) · OpenDJI upstream `804ef69` (Dec 29, 2026; 73 commits ahead of previous pin `df73290`).

This roadmap defines the phased integration of OpenDJI's Dec 16–29 N3 updates into OpenN3Display while preserving all safety invariants ([SAFETY.md](SAFETY.md)), license boundaries ([THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md)), and the mechanical engineering harness ([AGENTS.md](../AGENTS.md)).

---

## Phase Overview

| Phase | Scope | Evidence / Safety Boundary |
|---|---|---|
| **Phase 1** | Bump OpenDJI pin (`df73290` → `804ef69`) in `.github/workflows/release.yml`; port `usb_async` (`usb_async.{h,c}`, `usb_bulk.{h,c}`) and `soc_temp.h` into `device/analog-sdr/sdr/` and wire opt-in `--usb-async` + SoC temp telemetry into `s2_sdr_daemon_n3.c`; add `#136` deterministic USB device selection (`product_prefix`/`bus`/`address`) in `src/openn3display/device.py`; add `#142` MPU bounds check to `CMD_BENCH_TX` in `device/analog-sdr/s2_ap_hook.c` | `[OFFLINE]` host C + Python + ARM64 userspace build; default sync USB path unchanged until live soak test |
| **Phase 2** | Opt-in RAM-only runtime SELinux permissive via `ctl.loadrc` (`n3_selinux_policy` from OpenDJI `#131`) with pure-Python host v30 policy validator/extender (`src/openn3display/selinux_policy.py`) and `openn3display selinux <status\|enable\|disable>`, strictly opt-in and never modifying `/vendor` or `/system` | `[OFFLINE]` built 2026-12-31, PC tests + pulled N3 `precompiled_sepolicy` verification only; **never** runs `setenforce 0` automatically on default paths; live checklist: AGENT_KT §7.2 item 29 |
| **Phase 3** | Multi-firmware N3 `01.00.1000` & `01.00.1300` compatibility scaffolding: firmware-keyed `device/compatibility.json`, DCS `tar` traversal root helper module (for fw `>= 1000` where `19/31` is closed), and parameterized Sparrow2 hook offset profiles (`0900` / `1000` / `1300`) | `[OFFLINE]` fail-closed until verified `[LIVE]` on real `1000`/`1300` hardware; shipped `0900` radio hooks byte-for-byte preserved. Built 2026-12-31, PC tests only: the build number decides which firmware runs (app, loader, scripts, UI guard), `firmware_profiles` in `device/compatibility.json`, and a bench hook `build_hooks.ps1 -TargetN3_1000`; live checklist: AGENT_KT §7.2 item 28. **Not built:** the DCS `tar` helper, a loader for `1000`/`1300`, and any radio address for `1100` (nobody has dumped it) |
| **Phase 4** | Opt-in N3 `media0_pll` (`0xf5e44124`/`0xf5e4412c`) continuous `±100 ppm` 60 Hz display clock tracking (`#145`) for `device/video0-rx/n3_video0_rx.c` with strict register-signature precheck, `4 ppm / 50 ms` slew cap, and unconditional original-register restore on exit/signal | `[OFFLINE]` opt-in behind explicit flag; zero live PLL writes until explicitly approved by owner. Built 2026-12-30 as `--pll-follow` (`v0_pll_follow.h`), PC tests only; live checklist: AGENT_KT §7.2 item 27 |

---

## Mandatory Engineering & Harness Rules for Every Phase

1. **Read before coding:** `docs/ENGINEERING_PLAYBOOK.md`, `CLAUDE.md`, `AGENTS.md`, `docs/AGENT_KT.md`, `docs/SAFETY.md`, and `THIRD_PARTY_NOTICES.md`.
2. **Mechanical Harness:**
   - Complete `python tools/agent_harness/harness.py init-gate` (all 4 sections in `.agents/gates/feat-opendji-integration.md`) BEFORE editing any file in `src/`, `device/`, or `host/`.
   - Run full host Python (`C:\Development\OpenN3Display\.venv\Scripts\python.exe -m pytest -v tests`) and C unit tests, plus rebuild ARM64 userspace (`device/analog-sdr/build_userspace.ps1`) whenever device C sources change.
   - Run `python tools/agent_harness/blind_review.py` and achieve a matching-SHA `PASS` BEFORE every `git commit`.
   - Never bypass, weaken, or disable any harness hook. If 2 strikes occur on the same subsystem, STOP and report to the orchestrator/user.
3. **Strict License Isolation:**
   - Files taken from OpenDJI (`usb_async.*`, `usb_bulk.*`, `soc_temp.h`, `n3_selinux_policy.*`) keep their MIT headers and are listed in `THIRD_PARTY_NOTICES.md` (and verified by `tests/test_licenses.py`).
   - Never include AnalG3N-derived GPL headers inside `n3_video0_rx.c`, `n3_analog_disp.c`, `mod_n3_menu.c`, or `n3_dxgi_nvenc.cpp`.
4. **No live goggles execution in automated phases:** Do NOT touch attached hardware without explicit approval. Mark every newly verified item accurately as `[OFFLINE]` and list exact live bench tests needed.
