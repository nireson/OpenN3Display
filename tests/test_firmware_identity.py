# SPDX-License-Identifier: GPL-3.0-or-later
"""Which N3 firmware is this? The build number decides, not the version text.

On a real N3 with 01.00.1000 (build 32056) dji.prop.external_version still said 01.00.09.00 (OpenDJI, 2026-12-23).
Everything that is written for 01.00.0900 must leave such goggles alone: the PC app, the radio scripts and loader,
the launcher, DJI's UI with our guard, and the LCD clock option. Host tests only: nothing here ran on goggles."""

from __future__ import annotations

import json
from pathlib import Path
import re
import subprocess
from unittest.mock import MagicMock

import pytest

from openn3display import compat
from openn3display.compat import check_device_compatibility, load_compatibility_manifest
from openn3display.flow import last_line
from test_wave4_lifecycle import ROOT, _func, _read, _run_sh

DEVICE = ROOT.parent
MANIFEST = DEVICE / "compatibility.json"
STALE = "01.00.09.00"
KNOWN = {"29024": "01.00.0900", "32056": "01.00.1000", "35808": "01.00.1100", "38448": "01.00.1300"}
OTHER = [b for b in KNOWN if b != "29024"]
STRANGE = ["29025", "2902", "290240", "29024x", "029024", "2", "eng.user.1", "29024;reboot'", "29024 32056", "-29024"]


def _dev(stdout: str) -> MagicMock:
    dev = MagicMock()
    dev.shell.return_value = MagicMock(returncode=0, stdout=stdout, stderr="")
    return dev


def _ask(text: str, build: str | None, *, unknown_ok: bool = False, end: str = "\n") -> compat.CompatibilityResult:
    lines = ["DEV=e3t_zv300", f"FW0={text}", "FW1=", "FW2="] + ([] if build is None else [f"FW3={build}"]) + ["FW4="]
    return check_device_compatibility(_dev(end.join(lines) + end), allow_unknown_firmware=unknown_ok)


def _shipped() -> dict:
    return json.loads(MANIFEST.read_text(encoding="utf-8"))


# ------------------------------------------------------------------ the PC app


@pytest.mark.parametrize("unknown_ok", [False, True])
@pytest.mark.parametrize("text", [STALE, "", "01.00.10.00", "garbage"])
@pytest.mark.parametrize("build", OTHER)
def test_a_known_other_build_is_named_and_refused(build: str, text: str, unknown_ok: bool) -> None:
    res = _ask(text, build, unknown_ok=unknown_ok)
    assert not res.ok and res.device_id == "e3t_zv300" and res.firmware_version == KNOWN[build]
    assert f"{KNOWN[build]} build {build}" in res.reason and "verified: 01.00.0900" in res.reason
    assert "\n" not in res.reason
    # A version text that says something else is named too, so a report shows both.
    assert ("01.00.0900 in dji.prop.external_version" in res.reason) == (text == STALE)
    assert f"{KNOWN[build]} build {build}" in last_line(res.reason)       # what the app's page has room for


@pytest.mark.parametrize("unknown_ok", [False, True])
@pytest.mark.parametrize("text", [STALE, ""])
@pytest.mark.parametrize("build", STRANGE)
def test_an_unknown_build_is_never_0900(build: str, text: str, unknown_ok: bool) -> None:
    res = _ask(text, build, unknown_ok=unknown_ok)
    assert not res.ok and res.firmware_version == ""
    assert "Unknown firmware build" in res.reason and build in res.reason and "\n" not in res.reason


def test_a_very_long_build_does_not_fill_the_screen() -> None:
    res = _ask(STALE, "9" * 5000)
    assert not res.ok and len(res.reason) < 400


@pytest.mark.parametrize(("text", "build", "end"), [
    (STALE, "29024", "\n"), (STALE, "29024", "\r\n"), (STALE, "  29024  ", "\n"),
    (STALE, "", "\n"), (STALE, None, "\n"), ("01.00.0900", "29024", "\n"),
])
def test_0900_stays_0900(text: str, build: str | None, end: str) -> None:
    res = _ask(text, build, end=end)
    assert res.ok and res.firmware_version == "01.00.0900" and res.reason == "Verified e3t_zv300 fw 01.00.0900"


def test_the_build_alone_is_enough_for_the_app() -> None:
    res = _ask("", "29024")
    assert res.ok and res.firmware_version == "01.00.0900"


@pytest.mark.parametrize("text", ["01.00.10.00", "01.00.0800"])
def test_build_0900_with_another_version_text_is_refused(text: str) -> None:
    res = _ask(text, "29024")
    norm = text if text.count(".") == 2 else text[:8] + text[9:]
    assert not res.ok and norm in res.reason and "29024" in res.reason and "01.00.0900" in res.reason


def test_without_any_identity_the_answer_is_as_before() -> None:
    assert _ask("", "", unknown_ok=True).ok
    res = _ask("", "")
    assert not res.ok and "could not be confirmed" in res.reason


def test_the_build_is_asked_even_if_the_profile_forgets_it(tmp_path: Path) -> None:
    data = _shipped()
    data["targets"]["e3t_zv300"]["firmware_prop_keys"] = ["dji.prop.external_version"]
    path = tmp_path / "c.json"
    path.write_text(json.dumps(data), encoding="utf-8")
    dev = _dev(f"DEV=e3t_zv300\nFW0={STALE}\nFW2=32056\n")
    res = check_device_compatibility(dev, manifest_path=path)
    assert "echo FW2=$(getprop ro.build.version.incremental)" in dev.shell.call_args.args[0]
    assert not res.ok and "01.00.1000 build 32056" in res.reason


# ------------------------------------------------------------------ the profiles


def test_shipped_profiles() -> None:
    t = load_compatibility_manifest()["targets"]["e3t_zv300"]
    p = t["firmware_profiles"]
    assert {v["build"]: k for k, v in p.items()} == KNOWN
    assert [k for k, v in p.items() if v["live_verified"]] == t["supported_firmware"] == ["01.00.0900"]
    assert {k: v["status"] for k, v in p.items()} == {
        "01.00.0900": "supported", "01.00.1000": "experimental", "01.00.1100": "unmapped", "01.00.1300": "experimental"}
    assert set(p["01.00.1100"]) == {"build", "status", "live_verified"}      # nobody has dumped its radio


def test_experimental_profiles_hold_opendjis_values() -> None:
    """The values of e3t_zv300_1000 and e3t_zv300_1300 in OpenDJI 804ef69, sdr/s2_ap_bringup.py."""
    p = _shipped()["targets"]["e3t_zv300"]["firmware_profiles"]
    md5 = {"01.00.1000": ("9c06b4b14ab9c16457282adfa83f15cf", "ceb95f5db98fdb40628295b1e0ab5659"),
           "01.00.1300": ("fd48d1548bf3c4db636fd6114f100e86", "1d3c9e2b2aaa2ddb7c53164fa2484ab8")}
    for fw, (ap, l1c) in md5.items():
        q = p[fw]
        assert q["memory_signatures"] == {
            "omc_check": {"addr": "0x89c", "expected": "00022d91"},
            "l1c_band4_check": {"addr": "0x71047430", "expected": "0a8009eb"}}
        assert q["omc_slot"] == "0x8a0"
        assert q["l1c_band4_patches"] == [
            ["0x71047424", "0x00000000"], ["0x71047430", "0x0adf08ec"], ["0x71047434", "0x00537924"],
            ["0x7104743c", "0x00000000"], ["0x7104979c", "0x00000888"], ["0x710497a0", "0x000008ec"],
            ["0x710497b0", "0x01f40000"], ["0x710497b4", "0x02270000"]]
        assert q["radio_images"] == {"ap.img": {"size": 317344, "md5": ap}, "l1c.img": {"size": 647072, "md5": l1c}}
        assert q["ap_hook_target"] == "TARGET_N3_1000"


def _p(t: dict, fw: str) -> dict:
    return t["firmware_profiles"][fw]


BROKEN = {
    "1000 in supported_firmware only": lambda t: t["supported_firmware"].append("01.00.1000"),
    "1000 live_verified only": lambda t: _p(t, "01.00.1000").update(live_verified=True),
    "1000 status only": lambda t: _p(t, "01.00.1000").update(status="supported"),
    "1000 supported but not seen live": lambda t: (t["supported_firmware"].append("01.00.1000"),
                                                   _p(t, "01.00.1000").update(status="supported")),
    "1000 seen live but not listed": lambda t: _p(t, "01.00.1000").update(status="supported", live_verified=True),
    "0900 not seen live": lambda t: _p(t, "01.00.0900").update(live_verified=False),
    "0900 without a profile": lambda t: t["firmware_profiles"].pop("01.00.0900"),
    "one build for two firmwares": lambda t: _p(t, "01.00.1000").update(build="29024"),
    "build as a number": lambda t: _p(t, "01.00.1000").update(build=32056),
    "build empty": lambda t: _p(t, "01.00.1000").update(build=""),
    "build not digits": lambda t: _p(t, "01.00.1000").update(build="32056x"),
    "build with a line end": lambda t: _p(t, "01.00.1000").update(build="32056\n"),
    "build missing": lambda t: _p(t, "01.00.1000").pop("build"),
    "live_verified as text": lambda t: _p(t, "01.00.1000").update(live_verified="false"),
    "live_verified missing": lambda t: _p(t, "01.00.1000").pop("live_verified"),
    "unknown status": lambda t: _p(t, "01.00.1000").update(status="ok"),
    "status missing": lambda t: _p(t, "01.00.1000").pop("status"),
    "unknown profile key": lambda t: _p(t, "01.00.1000").update(note="x"),
    "firmware key format": lambda t: t["firmware_profiles"].update({"01.00.12.00": dict(_p(t, "01.00.1100"), build="1")}),
    "profile not an object": lambda t: t["firmware_profiles"].update({"01.00.1000": "32056"}),
    "no profiles": lambda t: t.pop("firmware_profiles"),
    "profiles empty": lambda t: t.update(firmware_profiles={}),
    "experimental without omc_check": lambda t: _p(t, "01.00.1000")["memory_signatures"].pop("omc_check"),
    "experimental without signatures": lambda t: _p(t, "01.00.1000").pop("memory_signatures"),
    "unknown signature key": lambda t: _p(t, "01.00.1000")["memory_signatures"]["omc_check"].update(mask="0"),
    "signature address": lambda t: _p(t, "01.00.1000")["memory_signatures"]["omc_check"].update(addr="89c"),
    "signature word": lambda t: _p(t, "01.00.1000")["memory_signatures"]["omc_check"].update(expected="22d91"),
    "omc_slot missing": lambda t: _p(t, "01.00.1000").pop("omc_slot"),
    "patch without a value": lambda t: _p(t, "01.00.1000")["l1c_band4_patches"].append(["0x71047424"]),
    "patches missing": lambda t: _p(t, "01.00.1000").pop("l1c_band4_patches"),
    "image without md5": lambda t: _p(t, "01.00.1000")["radio_images"]["ap.img"].pop("md5"),
    "image size as text": lambda t: _p(t, "01.00.1000")["radio_images"]["ap.img"].update(size="317344"),
    "image size true": lambda t: _p(t, "01.00.1000")["radio_images"]["ap.img"].update(size=True),
    "images missing": lambda t: _p(t, "01.00.1000").pop("radio_images"),
    "hook target missing": lambda t: _p(t, "01.00.1000").pop("ap_hook_target"),
    "addresses in an unmapped profile": lambda t: _p(t, "01.00.1100").update(omc_slot="0x8a0"),
    "addresses in the supported profile": lambda t: _p(t, "01.00.0900").update(omc_slot="0x890"),
}


@pytest.mark.parametrize("name", sorted(BROKEN))
def test_a_profile_that_contradicts_itself_stops_everything(tmp_path: Path, name: str) -> None:
    data = _shipped()
    BROKEN[name](data["targets"]["e3t_zv300"])
    path = tmp_path / "c.json"
    path.write_text(json.dumps(data), encoding="utf-8")
    with pytest.raises(ValueError, match="Invalid compatibility manifest"):
        load_compatibility_manifest(path)
    dev = _dev(f"DEV=e3t_zv300\nFW0={STALE}\nFW3=29024\n")
    assert not check_device_compatibility(dev, manifest_path=path).ok
    dev.shell.assert_not_called()


# ------------------------------------------------------------------ one number in every language


def test_every_check_pins_the_same_build() -> None:
    loader = re.search(r"LK_BUILDS\[\]\[2\] = \{(.*?)\};", _read("n3_lk_load.h"), re.S)
    assert loader and dict(re.findall(r'\{ "(\d+)", "([\d.]+)" \}', loader[1])) == KNOWN
    assert '#define LK_BUILD "29024"' in _read("n3_lk_load.h")
    assert "''|29024)" in _func(_read("n3_analog_launcher.sh"), "is_n3_0900")
    assert "''|29024)" in _func(_read("s2_rf_switch.sh"), "cmd_setup")
    assert '"29024"' in _read("n3_guard.h")
    assert '"29024"' in (DEVICE / "video0-rx" / "n3_video0_rx.c").read_text(encoding="utf-8")


def test_nothing_on_the_goggles_trusts_the_version_text_alone() -> None:
    """Every file that reads the version text also reads the build."""
    files = [p for d in ("analog-sdr", "video0-rx", "pc-display") for p in (DEVICE / d).rglob("*")
             if p.suffix in (".c", ".h", ".sh", ".py") and "test" not in p.name]
    readers = {p.name for p in files if b"dji.prop.external_version" in p.read_bytes()}
    assert readers == {"n3_lk_load.c", "s2_rf_switch.sh", "n3_analog_launcher.sh", "n3_guard.h", "n3_video0_rx.c"}
    for p in files:
        if p.name in readers:
            assert "ro.build.version.incremental" in p.read_text(encoding="utf-8"), p.name
    launcher = _read("n3_analog_launcher.sh")
    assert launcher.count("dji.prop.external_version") == 1 and launcher.count("is_n3_0900 ||") == 3


# ------------------------------------------------------------------ the scripts on the goggles


def _sh(value: str) -> str:
    return "'" + value.replace("'", "'\\''") + "'"


CASES = ([(STALE, b, "", False) for b in OTHER + STRANGE]
         + [(STALE, b, "1", False) for b in OTHER + STRANGE]      # the opt-out flag is for goggles that hide their version
         + [("", "32056", "1", False), (STALE, "29024", "", True), (STALE, "", "", True), ("", "", "1", True),
            ("", "29024", "", False), ("01.00.10.00", "29024", "", False), ("01.00.10.00", "29024", "1", True)])


@pytest.mark.parametrize(("text", "build", "allow", "passes"), CASES)
def test_radio_setup_looks_at_the_build_first(tmp_path: Path, text: str, build: str, allow: str, passes: bool) -> None:
    script = f"""
ALLOW_UNVERIFIED_FW={allow}
EXT={_sh(text)}; BUILD={_sh(build)}
ANALOG_HOME=. VENDOR_ODJI=. ODJI_DIR=. DIE_PROBE=./no_probe USB3_CTL=./no_ctl
acquire_lock() {{ return 0; }}
log_msg() {{ echo "$1" >> log.txt; }}
hook_mark_state() {{ echo other; }}
refuse_if_ui_bound() {{ return 1; }}
popup_set() {{ echo "popup $*" >> log.txt; }}
popup_dwell() {{ :; }}
popup_clear() {{ :; }}
setprop() {{ echo "setprop $*" >> log.txt; }}
stage_radio() {{ echo STAGED >> log.txt; }}
fail_and_revert() {{ echo "PAST_FW_CHECK $1" >> log.txt; }}
getprop() {{ case "$1" in ro.product.device) echo e3t_zv300 ;; dji.prop.external_version) printf '%s\\n' "$EXT" ;;
    ro.build.version.incremental) printf '%s\\n' "$BUILD" ;; esac; }}
""" + _func(_read("s2_rf_switch.sh"), "cmd_setup") + '\ncmd_setup 1\necho "RC=$?"\n'
    res = _run_sh(script, tmp_path)
    log = (tmp_path / "log.txt").read_text()
    assert "RC=1" in res.stdout.decode(), res.stderr.decode()
    assert ("PAST_FW_CHECK" in log) == passes and ("ABORT:" in log) == (not passes), log
    if not passes:
        assert "setprop" not in log and "STAGED" not in log
    if build in OTHER:
        assert f"build {build}" in log and KNOWN[build] in log


def test_the_shell_stage_is_only_reached_through_that_check() -> None:
    """The loader's refusal (exit 3) makes stage_radio use the shell path: it must be behind the same check."""
    rf = _read("s2_rf_switch.sh")
    assert len(re.findall(r"^\s*lk_stage_shell\b(?!\()", rf, re.M)) == 1 and "lk_stage_shell" in _func(rf, "stage_radio")
    calls = [ln for ln in rf.splitlines() if re.match(r"\s*stage_radio\b(?!\()", ln)]
    assert calls == ["    stage_radio || return 1"]
    setup = _func(rf, "cmd_setup")
    assert setup.index("ro.build.version.incremental") < setup.index("stage_radio || return 1")


@pytest.mark.parametrize(("text", "build", "yes"), [(STALE, "29024", True), (STALE, "", True), ("", "29024", False),
                                                    ("01.00.10.00", "29024", False)]
                         + [(STALE, b, False) for b in OTHER + STRANGE])
def test_launcher_pauses_and_guards_only_on_0900(tmp_path: Path, text: str, build: str, yes: bool) -> None:
    launcher = _read("n3_analog_launcher.sh")
    funcs = "".join(_func(launcher, f) for f in ("is_n3_0900", "bg_services_pause", "gfsk_pause", "guard_eligible"))
    (tmp_path / "mod.so").touch()
    script = f"""
EXT={_sh(text)}; BUILD={_sh(build)}
RUN_DIR=.; GFSK_MARK=./gfsk; GFSK_MIN_BOOT_SEC=20
getprop() {{ case "$1" in ro.product.device) echo e3t_zv300 ;; dji.prop.external_version) echo "$EXT" ;;
    ro.build.version.incremental) printf '%s\\n' "$BUILD" ;; init.svc.dji_media_server) echo running ;;
    init.svc.dji_gfsk_agent) echo running ;; dji.gfsk_agent_service) echo 1 ;; esac; }}
media_wanted() {{ return 1; }}
media_pause() {{ echo MEDIA; }}
boot_age_s() {{ echo 100; }}
sleep() {{ :; }}
setprop() {{ echo "SET $*"; }}
""" + funcs.replace("/vendor/mod_n3_menu.so", "./mod.so").replace("/proc/sys/kernel/random/boot_id", "./boot_id") + """
echo boot > ./boot_id
bg_services_pause
gfsk_pause
guard_eligible && echo GUARD
exit 0
"""
    res = _run_sh(script, tmp_path)
    out = res.stdout.decode()
    assert res.returncode == 0, res.stderr.decode()
    assert [w in out for w in ("MEDIA", "SET dji.gfsk_agent_service 0", "GUARD")] == [yes] * 3, out


# ------------------------------------------------------------------ the C checks


def _c(src: str, name: str) -> str:
    """One function of a C file, from its first line to the brace at the start of a line."""
    m = re.search(rf"^static [^;{{}}]*\b{name}\([^;{{}}]*\)\s*\{{.*?^\}}\n", src, re.S | re.M)
    assert m, name
    return m[0]


PROPS = r"""
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define PROP_VALUE_MAX 92
static const char *g_dev, *g_text, *g_build;
static int __system_property_get(const char *name, char *out)
{
    const char *v = !strcmp(name, "ro.product.device") ? g_dev : !strcmp(name, "dji.prop.external_version") ? g_text :
                    !strcmp(name, "ro.build.version.incremental") ? g_build : "";
    strcpy(out, v);
    return (int)strlen(v);
}
"""
MAIN = r"""
int main(int argc, char **argv)
{
    if (argc != 4) return 2;
    g_dev = argv[1]; g_text = argv[2]; g_build = argv[3];
    printf("%s\n", allowed() ? "YES" : "NO");
    return 0;
}
"""


def _loader_c() -> str:
    src = _read("n3_lk_load.c")
    return ('#include "n3_lk_load.h"\n' + PROPS + _c(src, "fail") + _c(src, "firmware_version") + _c(src, "check_profile")
            + "static int allowed(void) { return check_profile() == LK_OK; }\n" + MAIN)


def _guard_c() -> str:
    arm = _c(_read("n3_guard.h"), "guard_arm")
    return (PROPS + "typedef int pthread_t; static int armed;\nstatic void *guard_loop(void *u) { return u; }\n"
            "static int pthread_create(pthread_t *t, void *a, void *(*f)(void *), void *u) { (void)t; (void)a; (void)f; (void)u; return 0; }\n"
            "#define pthread_detach(t) ((void)(t))\n#define mlog(s) ((void)(s))\n" + arm
            + "static int allowed(void) { guard_arm(); return armed; }\n" + MAIN)


def _pll_c() -> str:
    src = (DEVICE / "video0-rx" / "n3_video0_rx.c").read_text(encoding="utf-8")
    body = _c(src, "pll_follow_try")
    gate = body[body.index("{") + 1:body.index("int (*reg_vsync)")]
    return PROPS + _c(src, "prop_is") + "static const char *gate(void)\n{\n" + gate + "    return NULL;\n}\n" + \
        "static int allowed(void) { return gate() == NULL; }\n" + MAIN


@pytest.fixture(scope="module")
def checks(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Path]:
    from shutil import which

    gcc = which("gcc") or which("clang")
    if not gcc:
        pytest.skip("Host C compiler unavailable")
    tmp = tmp_path_factory.mktemp("checks")
    out = {}
    for name, code in (("loader", _loader_c()), ("guard", _guard_c()), ("pll", _pll_c())):
        (tmp / f"{name}.c").write_text(code, encoding="utf-8")
        out[name] = tmp / f"{name}.exe"
        subprocess.run([gcc, "-std=gnu11", "-Wall", "-Wno-unused-function", "-Wno-unused-variable",
                        "-Wno-unused-const-variable", "-I", str(ROOT), str(tmp / f"{name}.c"), "-o", str(out[name])],
                       check=True, timeout=120)
    return out


@pytest.mark.parametrize("which_check", ["loader", "guard", "pll"])
def test_c_checks_refuse_every_other_build(checks: dict[str, Path], which_check: str) -> None:
    def ask(dev: str, text: str, build: str) -> tuple[str, str]:
        out = subprocess.run([str(checks[which_check]), dev, text, build], capture_output=True, check=True, timeout=20)
        lines = out.stdout.decode().split("\n")
        return lines[-2].strip(), out.stdout.decode() + out.stderr.decode()

    assert ask("e3t_zv300", STALE, "29024")[0] == "YES"
    assert ask("e3t_zv300", STALE, "")[0] == "YES"
    for build in OTHER + STRANGE + ["9" * 91]:
        answer, text = ask("e3t_zv300", STALE, build)
        assert answer == "NO", build
        if which_check == "loader":
            assert f"build '{build}'" in text and (KNOWN.get(build, "unknown") in text)
    assert ask("e3t_zv300", "01.00.10.00", "29024")[0] == "NO"
    assert ask("e3t_zv300", "", "29024")[0] == "NO"
    assert ask("e3t_zv902", STALE, "29024")[0] == "NO"
