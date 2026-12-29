# SPDX-License-Identifier: GPL-3.0-or-later
"""DUAL, AUTO and single antennas on QUAD's path (s2_sdr_daemon_n3.c ant_iq_ok): four chains in the ring, int8 I/Q, the
detector that follows the DC steps, and the chains that do not count named in the request (ODJI_CAP_CHAIN_DROP).

The receiver's own code runs against the radio model of test_bw20_antennas.py. What the hook does with the bits is in
test_quad_pi.py. All OFFLINE."""
from __future__ import annotations

from pathlib import Path

from test_bw20_antennas import DAEMON, NEW_RADIO, _func, _receiver, _request_program, _run, _set_antenna

OLD, NEW = "0x1ffu", "0x3ffu"           # hooks without and with ODJI_CAP_CHAIN_DROP
LSCMA = "0x7ffu"                        # and with ODJI_CAP_LSCMA

REQUESTS = r'''
static const u32 all[] = { 0u, 1u, 2u, 3u, 4u, ANT_DUAL, ANT_QUAD };
static void show(void)
{
    for (int i = 0; i < 7; i++) {
        g_ant_set = cur_ant = all[i]; g_quad_pa_checked = 1;
        request();
        printf("%x %s|", last_flags, ant_chain_name(ran));
    }
    puts("");
}
'''


def _requests(tmp_path: Path, main: str) -> list[str]:
    """setting:mask:I/Q flags:bytes, all FM flags, the name in analog.status; one line a show()."""
    code = _request_program(REQUESTS + main)
    return _run(tmp_path, code.replace("    ran = chain_id;\n", "    ran = chain_id; last_flags = fm_flags;\n")
                .replace("static u32 ran; ", "static u32 last_flags, ran; ")).replace("\r", "").splitlines()


def test_requests_at_10_mhz(tmp_path: Path) -> None:
    out = _requests(tmp_path, rf'''
int main(void)
{{
    fd = 3; hook_alive = 1; for (u32 i = 0u; i < 4u; i++) set_chain(i, 2u);
    g_rf_bw = 4u; g_bw5_v2 = g_gapfill = g_bigreq = 1; g_tune_quad4r = 1u; g_bw5_multi = 0u;
    g_hook_caps = {OLD}; show();
    g_hook_caps = {NEW}; show();
    /* everything that keeps the old paths, one at a time */
    g_no_ant_iq = 1; show(); g_no_ant_iq = 0;
    g_iq_dc = 0; show(); g_iq_dc = 1;                    /* no FP16, or no_iq_dc */
    g_tune_quad4r = 0u; show(); g_tune_quad4r = 1u;      /* the radio runs 2 chains */
    g_ant_iq_off = 1; show(); g_ant_iq_off = 0;
    g_hook_caps &= ~ODJI_CAP_IQ_MRC; show(); g_hook_caps = {NEW};      /* no_iq_mrc */
    g_quad_pa_fallback = 1; show(); g_hook_caps = {OLD}; show(); g_quad_pa_fallback = 0; g_hook_caps = {NEW};
    g_dual_fallback = 1; show(); g_hook_caps = {OLD}; show(); g_dual_fallback = 0; g_hook_caps = {NEW};
    g_video_mode = 1; show(); g_hook_caps = {OLD}; show();
    return 0;
}}''')
    old, new = out[0].split("|")[:-1], out[1].split("|")[:-1]
    names = ["ANT2", "ANT2", "ANT3", "RX0", "RX1", "DUAL2+3", "QUAD4R"]
    assert [r.split()[-1] for r in old] == [r.split()[-1] for r in new] == names
    assert old[6] == new[6]                                 # QUAD: the same request to the last bit
    quad = int(new[6].split()[1], 16)
    left_out = [0xB, 0xB, 0x7, 0xE, 0xD, 0x3, 0x0]          # RX0, RX1, ANT2, ANT3
    for setting, (was, now, drop) in enumerate(zip(old, new, left_out)):
        assert now.split()[0].split(":")[1:] == ["f", "60000", "2523136"], now
        assert int(now.split()[1], 16) == quad | drop << 20, now
        if setting < 6:
            assert was.split()[0].split(":")[1:] == [{0: "0", 5: "4"}.get(setting, str(setting - 1)), "0", "1261568"], was
    # the opt-out file, 2 chains and a refused ring: as with the old hook, to the last bit
    assert out[2] == out[4] == out[5] == out[0]
    # no FP16: QUAD on the older detector, the others as before
    assert out[3].split("|")[:6] == old[:6] and "f:20000:" in out[3].split("|")[6]
    assert all(int(r.split()[1], 16) >> 17 == 0 for r in out[6].split("|")[:-1])       # no I/Q at all
    assert out[7] == out[8] and out[9] == out[10] and out[11] == out[12]


def test_the_restart_count_goes_only_to_a_hook_that_knows_it(tmp_path: Path) -> None:
    """ODJI_CAP_LSCMA: bits 24..26 of the flags carry the count for every setting on the common ring, and nothing else
    changes. Without the bit, or without I/Q, they stay 0: there an older hook would read them."""
    for bw in (4, 5):
        out = _requests(tmp_path, rf'''
int main(void)
{{
    fd = 3; hook_alive = 1; for (u32 i = 0u; i < 4u; i++) set_chain(i, 2u);
    g_rf_bw = {bw}u; g_bw5_v2 = g_gapfill = g_bigreq = 1; g_tune_quad4r = 1u; g_bw5_multi = {bw - 4}u;
    g_hook_caps = {NEW}; show(); g_lscma.count = 5u; show();
    g_hook_caps = {LSCMA}; show(); g_lscma.count = 0u; show();
    g_lscma.count = 5u; g_iq_dc = 0; show(); g_iq_dc = 1;
    g_no_ant_iq = 1; show(); g_quad_pa_fallback = g_dual_fallback = 1; show();
    return 0;
}}''')
        flags = [[int(r.split()[1], 16) for r in line.split("|")[:-1]] for line in out]
        assert flags[0] == flags[1] == flags[3], bw
        assert all(f >> 24 == 0 for f in flags[0])
        assert flags[2] == [f | 5 << 24 for f in flags[0]], bw
        for line in out[4:]:
            for r in line.split("|")[:-1]:
                common = r.split()[0].split(":")[1] == "f" and int(r.split()[1], 16) & 0x20000
                assert int(r.split()[1], 16) >> 24 == (5 if common else 0), (bw, r)


def test_requests_at_20_mhz(tmp_path: Path) -> None:
    """The same as at 10 MHz on the 20 MHz ring. An older hook: one antenna on op 9, DUAL on all four."""
    out = _requests(tmp_path, rf'''
int main(void)
{{
    fd = 3; hook_alive = 1; for (u32 i = 0u; i < 4u; i++) set_chain(i, 2u);
    g_rf_bw = 5u; g_bw5_v2 = g_gapfill = g_bigreq = 1; g_tune_quad4r = 1u; g_bw5_multi = 1u;
    g_hook_caps = {NEW}; show(); printf("%s\n", bw_note()); g_ant_set = ANT_DUAL; printf("%s\n", bw_note());
    g_hook_caps = {OLD}; show(); g_ant_set = ANT_DUAL; printf("%s\n", bw_note()); g_hook_caps = {NEW};
    g_no_ant_iq = 1; show(); g_no_ant_iq = 0;
    g_dual_fallback = 1; show(); g_dual_fallback = 0;                   /* refused: one antenna for every setting */
    g_bw5_multi = 0u; g_tune_quad4r = 0u; show();                       /* no_bw5_multi */
    return 0;
}}''')
    new, old = out[0].split("|")[:-1], out[3].split("|")[:-1]
    assert out[1:3] == ["ok", "ok"] and out[4] == "four_antennas"
    left_out = [0xB, 0xB, 0x7, 0xE, 0xD, 0x3, 0x0]
    assert new[6] == old[6]
    quad = int(new[6].split()[1], 16)
    for now, drop in zip(new, left_out):
        assert now.split()[0].split(":")[1:] == ["f", "60000", "2523136"] and int(now.split()[1], 16) == quad | drop << 20, now
    assert [r.split()[-1] for r in new] == ["ANT2", "ANT2", "ANT3", "RX0", "RX1", "DUAL2+3", "QUAD4R"]
    assert [r.split()[0] for r in old[:5]] == ["0:0:60000:2523136"] + [f"{i}:{i - 1}:60000:2523136" for i in range(1, 5)]
    assert old[5].split()[0] == "6:f:60000:2523136" and old[5].split()[1:] == old[6].split()[1:]
    assert out[5] == out[3]
    assert all(r.split(":")[1] in "0123" and int(r.split()[1], 16) >> 20 == 0 for r in (out[6] + out[7]).split("|")[:-1])


START = r'''
static void begin(u32 ant)
{
    new_radio(ant, 1); new_caps = 0x3ffu; conf_bw = 4;
    set_mode_analog(); run_s(5);
}
static void now(const char *what) { printf("%s %u:%x:%x ", what, chains, shown_ant, shown_drop); }
'''


def _sessions() -> str:
    """The radio model, with a 10 MHz ring for four chains that can be refused, and what the last request left out."""
    code = _receiver()
    old = "    if (bw_word != 5u) { meas_word = 206489u; return 0; }          /* 10 MHz has its own tests */\n"
    assert code.count(old) == 1
    code = code.replace(old, r'''    if (bw_word != 5u) {
        int no = 0;
        if (asel == 0x0fu) {
            for (u32 i = 1u; i < 4u; i++) no |= mode(i) != mode(0u);          /* the 16-byte ring */
            if (chains != 4u) no = 1;
            if (refuse_ten) { no = 1; if (refuse_ten > 0) refuse_ten--; }
        }
        meas_word = no ? 412978u : 206489u;
        if (!no) return 0;
        refusals++; g_stream_err_site = 5u; g_stream_err_rc = 0xe0000006u;
        return -1;
    }
''').replace("static int refuse_multi,", "static int refuse_ten; static u32 shown_drop;\nstatic int refuse_multi,")
    return code.replace("shown_ant = asel;", "shown_ant = asel; shown_drop = drop;") + NEW_RADIO + _set_antenna() + START


def test_any_antenna_starts_on_four_chains_and_switching_needs_no_retune(tmp_path: Path) -> None:
    out = _run(tmp_path, _sessions() + r'''
int main(void)
{
    static const u32 first[] = { 0u, 2u, ANT_DUAL, ANT_QUAD };
    for (int i = 0; i < 4; i++) {
        fd = -1; hook_alive = 0; cur_mode = 0; g_radio_new = 1; g_tune_quad4r = 0u;
        begin(first[i]); now("start");
    }
    const int t = tunes;
    static const char *const to[] = { "set-antenna dual", "set-antenna auto", "set-antenna ant3", "set-antenna rx0", "set-antenna quad" };
    for (int i = 0; i < 5; i++) { command(to[i]); run_s(2); now(to[i] + 12); }
    printf("tunes=%d refusals=%d resets=%d", tunes - t, refusals, resets); bad_things();
    return 0;
}''')
    assert out == ("start 4:f:b start 4:f:7 start 4:f:3 start 4:f:0 dual 4:f:3 auto 4:f:b ant3 4:f:7 rx0 4:f:e quad 4:f:0 "
                   "tunes=0 refusals=0 resets=4 live_bw=0 under_ui=0 torn=0 added=0 mask0c=0")


def test_a_first_tune_with_dual_at_20_mhz_runs_four_chains_and_two_antennas(tmp_path: Path) -> None:
    out = _run(tmp_path, _sessions() + r'''
int main(void)
{
    begin(ANT_QUAD);
    fd = -1; hook_alive = 0; cur_mode = 0; g_radio_new = 1; g_tune_quad4r = 0u;
    new_radio(ANT_DUAL, 1); new_caps = 0x3ffu; conf_bw = 5; set_mode_analog(); run_s(20); now(bw_note());
    const int t = tunes;
    command("set-antenna auto"); run_s(2); now("auto"); command("set-antenna quad"); run_s(2); now("quad");
    printf("tunes=%d ", tunes - t);
    /* the ring is refused with one antenna set: two retunes, then that antenna alone, still at 20 MHz */
    command("set-antenna ant3"); run_s(2); refuse_multi = -1; run_s(30); now("ant3");
    printf("bw=%d resets=%d ends=%d", shown_bw, resets, ends); bad_things();
    return 0;
}''')
    assert out == ("ok 4:f:3 auto 4:f:b quad 4:f:0 tunes=0 ant3 4:1:0 bw=5 resets=2 ends=0 "
                   "live_bw=0 under_ui=0 torn=0 added=0 mask0c=0")


def test_a_refused_ring_goes_back_to_the_old_path_without_a_reset(tmp_path: Path) -> None:
    """Two retunes in place, as for QUAD, then the setting runs as before the change, on the same radio. It stays there
    until another antenna or channel is picked."""
    for ant, back, name in (("dual", "4:4:0", "DUAL2+3"), ("ant3", "4:1:0", "ANT3"), ("auto", "4:0:0", "AUTO")):
        out = _run(tmp_path, _sessions() + rf'''
int main(void)
{{
    begin(ANT_QUAD); command("set-antenna {ant}"); run_s(5);
    said[0] = 0;
    refuse_ten = 2; run_s(5); now("two"); printf("%d ", refusals);
    refuse_ten = -1; run_s(20); now("all"); printf("%d ", refusals);
    /* the log names the setting that was refused, not QUAD */
    printf("log=%d%d%d ", !!strstr(said, "10 MHz ({name}): cold start ring rate is not 15.36 MSPS"),
           !!strstr(said, "10 MHz ({name}): rate still wrong after 2 retunes"), !!strstr(said, "QUAD"));
    refuse_ten = 0; run_s(20); now("later");
    command("set-antenna {ant}"); run_s(2); now("again");
    command("set-antenna rx1"); run_s(2); now("rx1");
    printf("resets=%d ends=%d fallback=%d", resets, ends, g_dual_fallback); bad_things();
    return 0;
}}''')
        drop = {"dual": "3", "ant3": "7", "auto": "b"}[ant]
        assert out == (f"two 4:f:{drop} 2 all {back} 5 log=110 later {back} again {back} rx1 4:f:d "
                       "resets=1 ends=0 fallback=0 live_bw=0 under_ui=0 torn=0 added=0 mask0c=0"), ant


def test_mixed_path_modes_never_ask_for_the_ring(tmp_path: Path) -> None:
    out = _run(tmp_path, _sessions() + r'''
int main(void)
{
    new_radio(ANT_DUAL, 1); new_caps = 0x3ffu; conf_bw = 4; boot_mode[0] = 0x103u;     /* RX0 cannot be moved */
    set_mode_analog(); run_s(5); now("dual");
    command("set-antenna ant2"); run_s(2); now("ant2"); command("set-antenna quad"); run_s(2); now("quad");
    printf("refusals=%d resets=%d", refusals, resets);
    return 0;
}''')
    assert out == "dual 4:4:0 ant2 4:0:0 quad 4:4:0 refusals=0 resets=1"


def test_a_radio_that_leaves_usb_comes_back_on_the_old_path(tmp_path: Path) -> None:
    """Site 13 with one antenna on the 4-chain ring: that ring is not tried again until the pilot picks something else."""
    at = DAEMON.index("if (drop && cur_ant < ANT_DUAL && g_stream_err_site == 13u) {")
    branch = DAEMON[at:DAEMON.index("\n                    }\n", at) + 23]
    out = _run(tmp_path, _sessions() + rf'''
static void lost(u32 drop, u32 site) {{ g_stream_err_site = site; {branch} }}
int main(void)
{{
    begin(ANT_QUAD); command("set-antenna ant2"); run_s(2);
    lost(0u, 13u); lost(0xbu, 5u); run_s(2); now("other");
    lost(0xbu, 13u); fd = -1; hook_alive = 0; run_s(60); now("lost");
    command("set-antenna quad"); run_s(2); now("quad"); command("set-antenna ant2"); run_s(2); now("ant2");
    return 0;
}}''')
    assert out == "other 4:f:b lost 4:0:0 quad 4:f:0 ant2 4:f:b "


def test_another_antenna_is_a_new_picture_for_the_decoder() -> None:
    """All settings have mask 0x0f: the decoder's epoch follows the antennas, not the mask. The queued request differs in
    its flags, so it is read with the old state first (req_eq)."""
    assert "(chain_id | asel << 8) != s_last_stream_chain" in DAEMON
    assert "s_last_stream_chain = chain_id | asel << 8;" in DAEMON
    assert "((a->a3 ^ b->a3) & ~(7u << FM_FLG_LSCMA_SHIFT)) == 0u" in _func("static int req_eq(")
    # AUTO still measures ANT2 and ANT3 with its own capture, and a DMA timeout of the common ring says nothing about one
    assert "if (sel_ant == 0u && !drop) {\n                            g_auto_ant_idx ^= 1u;" in DAEMON
    assert "const u32 drop = !is_probe && ant_iq_on() ? ant_drop_mask(chain_id) : 0u;" in DAEMON
