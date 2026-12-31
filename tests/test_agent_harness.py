# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for the mechanical engineering-gate agent harness."""

from __future__ import annotations

import json
import os
import subprocess
import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[1]
HARNESS_DIR = REPO_ROOT / "tools" / "agent_harness"
if str(HARNESS_DIR) not in sys.path:
    sys.path.insert(0, str(HARNESS_DIR))

import blind_review  # noqa: E402
import harness  # noqa: E402

VALID_GATE = """# Pre-Code Engineering Gate

Branch: {branch}

## 1. Exact Promise
Never confirm Saved unless the newly recorded clip belongs to this session and contains decodable video.

## 2. Boundary & Tooling Check
We parse up to SPS/PPS/IDR slice headers and explicitly document that macroblock bit-errors are out of scope.

## 3. Data-Model & Identity Check
Track file ownership using device, inode, size, and header fingerprint instead of filename string alone.

## 4. Adversarial Break Attempts
- Replace the recorded file at the same pathname with a different clip before recovery runs.
- Feed a valid avc1 container whose mdat contains only SEI/filler NALs and zero coded video slices.
- Populate DCIM with 500 oversized filenames to try bypassing the 2-second scan deadline.
"""


def _git(cwd: Path, *args: str) -> None:
    proc = subprocess.run(
        ["git", *args],
        cwd=str(cwd),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        check=False,
    )
    assert proc.returncode == 0, f"git {args} failed: {proc.stderr}"


@pytest.fixture()
def temp_repo(tmp_path: Path) -> Path:
    repo = tmp_path / "repo"
    repo.mkdir()
    _git(repo, "init", "-b", "feat/test-fix")
    _git(repo, "config", "user.email", "test@example.com")
    _git(repo, "config", "user.name", "Test User")
    (repo / "src").mkdir()
    (repo / "src" / "app.py").write_text("print('ok')\n", encoding="utf-8")
    (repo / "device").mkdir()
    (repo / "device" / "rec.c").write_text("int ok = 1;\n", encoding="utf-8")
    (repo / "docs").mkdir()
    (repo / "docs" / "note.md").write_text("# Note\n", encoding="utf-8")
    (repo / "tests").mkdir()
    (repo / "tests" / "test_ok.py").write_text("def test_ok(): assert True\n", encoding="utf-8")
    _git(repo, "add", ".")
    _git(repo, "commit", "-m", "initial")
    return repo


def _ag_pretool(cwd: Path, name: str, args: dict[str, object]) -> dict[str, object]:
    return {
        "hookEventName": "PreToolUse",
        "cwd": str(cwd),
        "toolCall": {"id": "t1", "name": name, "args": args},
    }


def _cc_pretool(cwd: Path, name: str, args: dict[str, object]) -> dict[str, object]:
    return {
        "hook_event_name": "PreToolUse",
        "cwd": str(cwd),
        "tool_name": name,
        "tool_input": args,
    }


def test_hooks_json_and_claude_settings_are_valid_json() -> None:
    ag_hooks = json.loads((REPO_ROOT / ".agents" / "hooks.json").read_text(encoding="utf-8"))
    assert "engineering-gate" in ag_hooks
    assert ag_hooks["engineering-gate"]["enabled"] is True
    assert ag_hooks["engineering-gate"]["PreToolUse"]
    assert ag_hooks["engineering-gate"]["Stop"]

    cc_settings = json.loads((REPO_ROOT / ".claude" / "settings.json").read_text(encoding="utf-8"))
    assert "hooks" in cc_settings
    assert cc_settings["hooks"]["PreToolUse"]
    assert cc_settings["hooks"]["Stop"]


def test_precode_gate_blocks_prod_edits_until_valid(temp_repo: Path) -> None:
    target = str(temp_repo / "src" / "app.py")

    # 1. Missing gate denies both Antigravity and Claude Code (including brand-new nested prod files)
    res_ag = harness.evaluate_hook(_ag_pretool(temp_repo, "edit_file", {"Path": target}))
    assert res_ag["decision"] == "deny"
    assert "PRE-CODE GATE" in res_ag["reason"]

    new_nested = str(temp_repo / "src" / "new_pkg" / "new_mod.py")
    res_new = harness.evaluate_hook(_ag_pretool(temp_repo, "write_file", {"Path": new_nested}))
    assert res_new["decision"] == "deny"
    assert "PRE-CODE GATE" in res_new["reason"]

    res_cc = harness.evaluate_hook(_cc_pretool(temp_repo, "Edit", {"file_path": target}))
    assert res_cc["hookSpecificOutput"]["permissionDecision"] == "deny"

    # 2. Docs and gate-file edits are still allowed without a gate
    doc_target = str(temp_repo / "docs" / "note.md")
    assert harness.evaluate_hook(_ag_pretool(temp_repo, "edit_file", {"Path": doc_target}))["decision"] == "allow"

    # 3. Template/placeholder gate is still rejected
    assert harness.main(["init-gate", "--repo", str(temp_repo)]) == 0
    res_stub = harness.evaluate_hook(_ag_pretool(temp_repo, "edit_file", {"Path": target}))
    assert res_stub["decision"] == "deny"

    # 4. Wrong branch header is rejected
    gpath = harness.gate_path(temp_repo, "feat/test-fix")
    gpath.write_text(VALID_GATE.format(branch="wrong/branch"), encoding="utf-8")
    res_wrong_br = harness.evaluate_hook(_ag_pretool(temp_repo, "edit_file", {"Path": target}))
    assert res_wrong_br["decision"] == "deny"
    assert "Branch header mismatch" in res_wrong_br["reason"]

    # 5. Complete valid gate allows production edit
    gpath.write_text(VALID_GATE.format(branch="feat/test-fix"), encoding="utf-8")
    assert harness.evaluate_hook(_ag_pretool(temp_repo, "edit_file", {"Path": target}))["decision"] == "allow"
    assert harness.evaluate_hook(_cc_pretool(temp_repo, "Edit", {"file_path": target})) == {}


def test_direct_tampering_with_verdict_strikes_or_harness_is_blocked(temp_repo: Path) -> None:
    vpath = str(harness.verdict_path(temp_repo, "feat/test-fix"))
    spath = str(harness.strikes_path(temp_repo))

    assert harness.evaluate_hook(_ag_pretool(temp_repo, "write_file", {"Path": vpath}))["decision"] == "deny"
    assert harness.evaluate_hook(_cc_pretool(temp_repo, "Write", {"file_path": spath}))["hookSpecificOutput"]["permissionDecision"] == "deny"

    # Shell tampering blocked, read-only cat allowed
    res_sh = harness.evaluate_hook(
        _ag_pretool(temp_repo, "run_command", {"CommandLine": "echo '{}' > .agents/gates/strikes.json"})
    )
    assert res_sh["decision"] == "deny"
    res_cat = harness.evaluate_hook(
        _ag_pretool(temp_repo, "run_command", {"CommandLine": "cat .agents/gates/strikes.json"})
    )
    assert res_cat["decision"] == "allow"

    # Editing harness itself forces user approval
    hook_cfg = str(temp_repo / ".agents" / "hooks.json")
    assert harness.evaluate_hook(_ag_pretool(temp_repo, "edit_file", {"Path": hook_cfg}))["decision"] == "force_ask"

    # Running approve-redesign forces user approval
    res_app = harness.evaluate_hook(
        _ag_pretool(
            temp_repo,
            "run_command",
            {"CommandLine": 'python tools/agent_harness/harness.py strike approve-redesign device/rec.c --note "ok"'},
        )
    )
    assert res_app["decision"] == "force_ask"


def test_blind_review_commit_gate_staleness_and_two_strikes(temp_repo: Path) -> None:
    gpath = harness.gate_path(temp_repo, "feat/test-fix")
    gpath.parent.mkdir(parents=True, exist_ok=True)
    gpath.write_text(VALID_GATE.format(branch="feat/test-fix"), encoding="utf-8")

    # Modify production file
    (temp_repo / "device" / "rec.c").write_text("int ok = 2;\n", encoding="utf-8")

    # Commit blocked before blind review (including via git -C from outside repo!)
    res_commit = harness.evaluate_hook(
        _ag_pretool(
            temp_repo.parent,
            "run_command",
            {"CommandLine": f'git -C "{temp_repo}" commit -m "wip"'},
        )
    )
    assert res_commit["decision"] == "deny"
    assert "Blind Adversarial Review required" in res_commit["reason"]

    # Stop hook blocks once, then allows when continuationActive/stop_hook_active is True
    stop1 = harness.evaluate_hook({"hookEventName": "Stop", "cwd": str(temp_repo), "continuationActive": False})
    assert stop1["decision"] == "continue"
    stop2 = harness.evaluate_hook({"hookEventName": "Stop", "cwd": str(temp_repo), "continuationActive": True})
    assert stop2["decision"] == "allow"

    cc_stop1 = harness.evaluate_hook({"hook_event_name": "Stop", "cwd": str(temp_repo), "stop_hook_active": False})
    assert cc_stop1["decision"] == "block"
    cc_stop2 = harness.evaluate_hook({"hook_event_name": "Stop", "cwd": str(temp_repo), "stop_hook_active": True})
    assert cc_stop2 == {}

    # Run blind review returning FAIL twice -> triggers Two-Strike Hard Stop
    fail_cmd = [
        sys.executable,
        "-c",
        "import sys; sys.stdin.read(); print('Found bug\\nVERDICT: FAIL\\nFAILING_FILES: device/rec.c\\nSUMMARY: broken')",
    ]
    rc1, v1 = blind_review.run_blind_review(temp_repo, reviewer_cmd=fail_cmd)
    assert rc1 == 2
    assert v1["recorded_strikes"] == {"device/rec.c": 1}
    assert harness.evaluate_hook(_ag_pretool(temp_repo, "edit_file", {"Path": str(temp_repo / "device" / "rec.c")}))["decision"] == "allow"

    rc2, v2 = blind_review.run_blind_review(temp_repo, reviewer_cmd=fail_cmd)
    assert rc2 == 2
    assert v2["recorded_strikes"] == {"device/rec.c": 2}
    res_strike = harness.evaluate_hook(
        _ag_pretool(temp_repo, "edit_file", {"Path": str(temp_repo / "device" / "rec.c")})
    )
    assert res_strike["decision"] == "deny"
    assert "TWO-STRIKE HARD STOP" in res_strike["reason"]

    # Redesign approval resets strike counter
    assert harness.approve_redesign(temp_repo, "device/rec.c", "use inode+fingerprint", "feat/test-fix") is True
    assert harness.evaluate_hook(_ag_pretool(temp_repo, "edit_file", {"Path": str(temp_repo / "device" / "rec.c")}))["decision"] == "allow"

    # Run blind review returning PASS -> commit and Stop now allowed
    pass_cmd = [
        sys.executable,
        "-c",
        "import sys; body = sys.stdin.read(); assert 'int ok = 2;' in body; print('All good\\nVERDICT: PASS\\nSUMMARY: verified')",
    ]
    rc_pass, v_pass = blind_review.run_blind_review(temp_repo, reviewer_cmd=pass_cmd)
    assert rc_pass == 0
    assert v_pass["verdict"] == "PASS"

    assert harness.evaluate_hook(
        _ag_pretool(temp_repo, "run_command", {"CommandLine": 'git commit -m "done"'})
    )["decision"] == "allow"
    assert harness.evaluate_hook({"hookEventName": "Stop", "cwd": str(temp_repo), "continuationActive": False})["decision"] == "allow"

    # 1-byte edit invalidates the PASS verdict immediately
    (temp_repo / "device" / "rec.c").write_text("int ok = 3;\n", encoding="utf-8")
    res_stale = harness.evaluate_hook(
        _ag_pretool(temp_repo, "run_command", {"CommandLine": 'git commit -m "sneaky"'})
    )
    assert res_stale["decision"] == "deny"
    assert "STALE" in res_stale["reason"]


def test_the_stop_hook_lets_the_blind_reviewer_give_its_verdict(temp_repo: Path) -> None:
    """The reviewer runs in the same project, so the same Stop hook asked it for a verdict and replaced its answer."""
    gpath = harness.gate_path(temp_repo, "feat/test-fix")
    gpath.parent.mkdir(parents=True, exist_ok=True)
    gpath.write_text(VALID_GATE.format(branch="feat/test-fix"), encoding="utf-8")
    (temp_repo / "device" / "rec.c").write_text("int ok = 2;\n", encoding="utf-8")
    hook = [sys.executable, str(HARNESS_DIR / "harness.py"), "hook"]
    stop = json.dumps({"hook_event_name": "Stop", "cwd": str(temp_repo), "stop_hook_active": False})
    commit = json.dumps(_cc_pretool(temp_repo, "Bash", {"command": 'git commit -m "x"'}))
    # A reviewer that is asked at its end, as Claude Code does it: only an unhindered one gives its verdict.
    reviewer = [sys.executable, "-c", f"""
import json, subprocess, sys
sys.stdin.read()
ask = lambda text: json.loads(subprocess.run({hook!r}, input=text, capture_output=True, text=True, encoding="utf-8").stdout)
stop, commit = ask({stop!r}), ask({commit!r})
assert commit["hookSpecificOutput"]["permissionDecision"] == "deny"  # only the end of the review is free
print("I may not stop yet" if stop else "Fine\\nVERDICT: PASS\\nSUMMARY: ok")
"""]
    rc, verdict = blind_review.run_blind_review(temp_repo, reviewer_cmd=reviewer)
    assert (rc, verdict["verdict"]) == (0, "PASS"), verdict
    # Everybody else is still stopped without a verdict.
    harness.verdict_path(temp_repo, "feat/test-fix").unlink()
    assert harness.evaluate_hook(json.loads(stop))["decision"] == "block"


@pytest.mark.parametrize("script", [
    "print('No verdict at all')",
    "print('VERDICT: maybe')",
    "print('VERDICT: PASS'); sys.exit(1)",
    "open('device/rec.c', 'w').write('changed'); print('VERDICT: PASS')",
])
def test_a_review_without_a_clear_verdict_is_no_strike_and_no_pass(temp_repo: Path, script: str) -> None:
    gpath = harness.gate_path(temp_repo, "feat/test-fix")
    gpath.parent.mkdir(parents=True, exist_ok=True)
    gpath.write_text(VALID_GATE.format(branch="feat/test-fix"), encoding="utf-8")
    (temp_repo / "device" / "rec.c").write_text("int ok = 2;\n", encoding="utf-8")
    (temp_repo / "src" / "app.py").write_text("print('two')\n", encoding="utf-8")
    cmd = [sys.executable, "-c", "import sys; sys.stdin.read(); " + script]
    rc, verdict = blind_review.run_blind_review(temp_repo, reviewer_cmd=cmd)
    assert rc == 3 and verdict["verdict"] == "NONE" and verdict["recorded_strikes"] == {}
    assert harness.load_strikes(temp_repo) == {}
    res = harness.evaluate_hook(_ag_pretool(temp_repo, "run_command", {"CommandLine": 'git commit -m "x"'}))
    assert res["decision"] == "deny" and "not PASS" in res["reason"]


def test_harness_cli_clean_under_strict_encoding_warnings(temp_repo: Path) -> None:
    env = dict(os.environ)
    env["PYTHONWARNDEFAULTENCODING"] = "1"
    payload = json.dumps(_ag_pretool(temp_repo, "edit_file", {"Path": str(temp_repo / "src" / "app.py")}))
    proc = subprocess.run(
        [sys.executable, "-W", "error::EncodingWarning", str(HARNESS_DIR / "harness.py"), "hook"],
        cwd=str(temp_repo),
        input=payload,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        env=env,
        check=False,
    )
    assert proc.returncode == 0, proc.stderr
    assert json.loads(proc.stdout)["decision"] == "deny"
