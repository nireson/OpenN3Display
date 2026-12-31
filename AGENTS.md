<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# OpenN3Display — Agent Working Rules

Read these three files before starting any research, bugfix, plan, or release:
1. [docs/ENGINEERING_PLAYBOOK.md](docs/ENGINEERING_PLAYBOOK.md) — Golden rule, postmortems, research protocol, verification & release gates.
2. [CLAUDE.md](CLAUDE.md) — Safety invariants, codebase map, N3 platform rules, and PowerShell/build commands.
3. [docs/AGENT_KT.md](docs/AGENT_KT.md) — Verified N3 address map, negative-result traps, and open hardware tests.

## Mandatory Design & Verification Rules (Every Task)

1. **Think from first principles and established engineering — never band-aid:**
   - Before writing a workaround, step back and ask: *"What is the real physical, OS, or mathematical root cause? We are not the first engineers to hit this — how do RF/DSP, Linux systems, or embedded engineering already solve this properly?"*
   - Real examples from this repo: on #83, rejecting a daemon band-aid that dropped two antennas and instead using standard adaptive beamforming (Tracked LS-CMA + orthogonal deflation); on #81, reading the kernel log (`rt_throttle send signal:37`) and handling Linux `force_sig` properly instead of masking crashes with blind resets.
   - Only use a temporary mitigation when a hardware or ROM limit genuinely blocks the root fix — and label it clearly as a temporary limit.

2. **No symptom patches — start from the invariant across the whole system:**
   - Before proposing or coding a fix, list **every producer**, **every consumer** (both goggles binaries/scripts *and* the PC app in `src/openn3display/`), and the **exact invariant** that must never be violated (for example: *never report `Saved` on either the goggles or the PC app unless a verified clip was explicitly confirmed saved*).
   - Never narrow a fix to only the single example from a bug report or review while leaving sibling states, alternate consumers, or follow-up transitions broken.

3. **Mandatory self-red-team before presenting any plan or patch:**
   - Before presenting a plan or claiming a fix is ready, run an explicit adversarial pass trying to **break your own proposal** with hostile inputs and edge cases:
     - Stale or failed status writes (e.g., `/data` full leaving `recording`/`rollover` behind)
     - Missing filenames, 0-byte files, truncated/malformed containers (e.g., `moov` with no video track, truncated `mdat` past EOF)
     - Repeated or overlapping events (e.g., double 4 GB splits overwriting a pending slot, repeated `EIO`/`EACCES` errors)
     - All enum/state values (not just the happy path and one failure value)
     - Abnormal exits, timeouts, and leftover background processes in tests
   - Audit your own verification plan too: ensure every test asserts the **intended invariant**, not an artifact of the old buggy behavior.

4. **Never ship a paper-only check:**
   - Every proposed rule or fix must be executed against **hostile fixtures** in real C/Python/shell tests (and confirmed to **fail before the fix and pass after**) before claiming it works.
   - If a check could not be run, explicitly label it as unexecuted (`[ASSUMPTION]` / not run) — never present a code-reading estimate as verification.

## Mechanical Engineering Harness (Enforced by Hooks)

Workspace hooks (`.agents/hooks.json` and `.claude/settings.json`) mechanically enforce three gates via `tools/agent_harness/harness.py` and `tools/agent_harness/blind_review.py`:

1. **Pre-Code Gate (blocks edits to `src/`, `device/`, `host/`):**
   - Run `python tools/agent_harness/harness.py init-gate` and complete all 4 sections in `.agents/gates/<branch>.md` (exact promise, boundary/tooling check, data-model/identity check, and >= 3 concrete adversarial break attempts) before editing production code.
2. **Zero-Context Blind Adversarial Review (blocks `git commit` and triggers `Stop` check):**
   - Before committing or claiming production changes are ready, run `python tools/agent_harness/blind_review.py`. It launches a fresh, zero-context reviewer on the promise + diff and stamps `.agents/gates/<branch>.verdict.json` with the exact diff SHA-256. Any subsequent code edit invalidates the verdict.
3. **Two-Strike Hard Stop (blocks 3rd edit cycle on the same subsystem):**
   - Each `FAIL` from `blind_review.py` increments `.agents/gates/strikes.json`. At 2 strikes on a file/subsystem, edits are blocked until you stop patching, present 2–3 structural redesign or scope options to the user, and obtain explicit approval for `python tools/agent_harness/harness.py strike approve-redesign <target> --note "..."`.
4. **Never bypass, tamper with, or disable harness hooks or gate/verdict/strike state.** If a hook blocks you, satisfy the gate or escalate to the user.
