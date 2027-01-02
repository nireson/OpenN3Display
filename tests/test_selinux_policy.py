# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit and hostile-input tests for opt-in RAM-only SELinux policy loading (Phase 2)."""

from __future__ import annotations

import hashlib
from pathlib import Path
import re
import struct
import subprocess
from typing import Any

import pytest

from openn3display import cli, selinux_policy
from openn3display.config import StreamConfig
from openn3display.device import DEVICE_SCRATCH, DeviceController
from openn3display.selinux_policy import (
    PolicyFormatError,
    SEPOLICY_HEADER,
    SEPOLICY_MAGIC,
    SEPOLICY_MAX_BYTES,
    SEPOLICY_VERSION,
    extend_sepolicy,
    validate_sepolicy,
)

REPO = Path(__file__).resolve().parents[1]
REAL_N3_SEPOLICY = Path(r"C:\Development\OpenN3Display\build\bench\session3\precompiled_sepolicy")


def _ebitmap_empty() -> bytes:
    return struct.pack("<III", 64, 0, 0)


def _ebitmap_bits(*bits: int) -> bytes:
    if not bits:
        return _ebitmap_empty()
    buckets: dict[int, int] = {}
    for b in bits:
        sb = (b // 64) * 64
        buckets[sb] = buckets.get(sb, 0) | (1 << (b % 64))
    ordered = sorted(buckets.items())
    highbit = ordered[-1][0] + 64
    out = bytearray(struct.pack("<III", 64, highbit, len(ordered)))
    for sb, mask in ordered:
        out += struct.pack("<IQ", sb, mask)
    return bytes(out)


def _mls_level(sens: int = 1) -> bytes:
    return struct.pack("<I", sens) + _ebitmap_empty()


def _mls_range(sens: int = 1) -> bytes:
    return struct.pack("<II", 1, sens) + _ebitmap_empty()


def _cons_node(perms: int, exprs: list[tuple[int, int, int, bytes]]) -> bytes:
    """Serialize one kernel ``constraint_node`` (``write_cons_helper`` in ``policydb.c``)."""
    out = bytearray(struct.pack("<II", perms, len(exprs)))
    for etype, attr, op, extra in exprs:
        out += struct.pack("<III", etype, attr, op) + extra
    return bytes(out)


def _cexpr_names_payload(*bits: int) -> bytes:
    """Serialize ``CEXPR_NAMES`` payload: ``names`` ebitmap + v29+ ``type_set``."""
    return _ebitmap_bits(*bits) + _ebitmap_bits(*bits) + _ebitmap_empty() + struct.pack("<I", 0)


def _build_synthetic_v30(
    *,
    av_entries: list[tuple[int, int, int, int, int]] | None = None,
    include_su: bool = True,
    include_setenforce_perm: bool = True,
    cond_nodes: int = 0,
    file_constraints: list[bytes] | None = None,
    file_validatetrans: list[bytes] | None = None,
    full_tail_sections: bool = False,
) -> bytes:
    """Construct a minimal, structurally complete kernel v30 MLS binary SELinux policy."""
    out = bytearray()
    out += struct.pack("<II", SEPOLICY_MAGIC, len(SEPOLICY_HEADER)) + SEPOLICY_HEADER
    out += struct.pack("<IIII", SEPOLICY_VERSION, 1, 8, 7)
    out += _ebitmap_bits(0, 1)  # policycaps
    out += _ebitmap_empty()  # permissive_map

    # 0: SYM_COMMONS -> "file" common with open(1), read(2), write(3), getattr(4)
    com_perms = [("open", 1), ("read", 2), ("write", 3), ("getattr", 4)]
    out += struct.pack("<II", 1, 1)
    out += struct.pack("<IIII", 4, 1, 4, len(com_perms)) + b"file"
    for pname, pval in com_perms:
        pb = pname.encode()
        out += struct.pack("<II", len(pb), pval) + pb

    # 1: SYM_CLASSES -> security(1), file(2, inherits file), dir(3, inherits file + search=5)
    sec_perms = [("compute_av", 1)] + ([("setenforce", 2)] if include_setenforce_perm else [])
    cls_defs = [
        ("security", None, 1, len(sec_perms), sec_perms),
        ("file", "file", 2, 4, []),
        ("dir", "file", 3, 5, [("search", 5)]),
    ]
    out += struct.pack("<II", 3, len(cls_defs))
    for cname, com, cval, p_nprim, cperms in cls_defs:
        cb = cname.encode()
        comb = com.encode() if com else b""
        cons_list = (file_constraints or []) if cname == "file" else []
        val_list = (file_validatetrans or []) if cname == "file" else []
        out += struct.pack("<IIIIII", len(cb), len(comb), cval, p_nprim, len(cperms), len(cons_list))
        out += cb + comb
        for pname, pval in cperms:
            pb = pname.encode()
            out += struct.pack("<II", len(pb), pval) + pb
        for cnode in cons_list:
            out += cnode
        out += struct.pack("<I", len(val_list))  # nval (validatetrans)
        for vnode in val_list:
            out += vnode
        out += struct.pack("<IIII", 0, 0, 0, 0)  # default_user/role/range/type

    # 2: SYM_ROLES -> object_r(1), r(2)
    out += struct.pack("<II", 2, 2)
    for rname, rval in (("object_r", 1), ("r", 2)):
        rb = rname.encode()
        out += struct.pack("<III", len(rb), rval, 0) + rb + _ebitmap_bits(0) + _ebitmap_bits(rval - 1)

    # 3: SYM_TYPES -> kernel(1), selinuxfs(2), init(3), [su(4)]
    tdefs = [("kernel", 1), ("selinuxfs", 2), ("init", 3)]
    if include_su:
        tdefs.append(("su", 4))
    out += struct.pack("<II", len(tdefs), len(tdefs))
    for tname, tval in tdefs:
        tb = tname.encode()
        out += struct.pack("<IIII", len(tb), tval, 1, 0) + tb

    # 4: SYM_USERS -> u(1)
    out += struct.pack("<II", 1, 1)
    out += struct.pack("<III", 1, 1, 0) + b"u" + _ebitmap_bits(0, 1) + _mls_range(1) + _mls_level(1)

    # 5: SYM_BOOLS -> debug_bool(1)
    out += struct.pack("<II", 1, 1)
    out += struct.pack("<III", 1, 0, 10) + b"debug_bool"

    # 6: SYM_LEVELS -> s0(1)
    out += struct.pack("<II", 1, 1)
    out += struct.pack("<II", 2, 0) + b"s0" + _mls_level(1)

    # 7: SYM_CATS -> c0(1)
    out += struct.pack("<II", 1, 1)
    out += struct.pack("<III", 2, 1, 0) + b"c0"

    # te_avtab
    entries = av_entries if av_entries is not None else [(3, 1, 1, 1, 1)]
    out += struct.pack("<I", len(entries))
    for st, tt, tc, spec, datum in entries:
        out += struct.pack("<HHHHI", st, tt, tc, spec, datum)

    # cond_list
    out += struct.pack("<I", cond_nodes)
    for _ in range(cond_nodes):
        out += struct.pack("<II", 0, 1) + struct.pack("<II", 1, 1)
        out += struct.pack("<I", 1) + struct.pack("<HHHHI", 3, 2, 2, 1, 1)
        out += struct.pack("<I", 0)

    if full_tail_sections:
        # role_trans (r -> init : file -> object_r), role_allow (r -> object_r), filename_trans
        out += struct.pack("<I", 1) + struct.pack("<IIII", 2, 3, 1, 2)
        out += struct.pack("<I", 1) + struct.pack("<II", 2, 1)
        out += struct.pack("<I", 1) + struct.pack("<I", 3) + b"dev" + struct.pack("<IIII", 3, 2, 2, 2)
        ctx = struct.pack("<III", 1, 1, 2) + _mls_range(1)
        # ocons[0..6]: ISID, FS, PORT, NETIF, NODE, FSUSE, NODE6
        out += struct.pack("<I", 1) + struct.pack("<I", 1) + ctx
        out += struct.pack("<I", 1) + struct.pack("<I", 5) + b"sysfs" + ctx + ctx
        out += struct.pack("<I", 1) + struct.pack("<III", 6, 80, 80) + ctx
        out += struct.pack("<I", 1) + struct.pack("<I", 3) + b"lo0" + ctx + ctx
        out += struct.pack("<I", 1) + struct.pack("<II", 0x7F000001, 0xFF000000) + ctx
        out += struct.pack("<I", 1) + struct.pack("<II", 1, 4) + b"ext4" + ctx
        out += struct.pack("<I", 1) + (b"\x00" * 32) + ctx
        # genfs + range_trans
        out += struct.pack("<I", 1) + struct.pack("<I", 4) + b"proc" + struct.pack("<I", 1)
        out += struct.pack("<I", 1) + b"/" + struct.pack("<I", 2) + ctx
        out += struct.pack("<I", 1) + struct.pack("<III", 3, 2, 2) + _mls_range(1)
    else:
        # role_trans, role_allow, filename_trans
        out += struct.pack("<III", 0, 0, 0)
        # ocons[0..6]
        out += struct.pack("<IIIIIII", 0, 0, 0, 0, 0, 0, 0)
        # genfs, range_trans
        out += struct.pack("<II", 0, 0)
    # type_attr_map (one per primary type)
    for i in range(len(tdefs)):
        out += _ebitmap_bits(i)

    # Pad to >= 1024 B? Wait: keep synthetic policy valid at any size, or add types if >= 1024 B needed for pull tests!
    return bytes(out)


def _build_device_sized_v30(**kw: Any) -> bytes:
    """Synthetic v30 policy >= 1024 B so device pull size checks (1024..8 MiB) pass."""
    base = bytearray(_build_synthetic_v30(**kw))
    # Add extra valid avtab rules on init(3) -> selinuxfs(2) / kernel(1) or genfs entries if < 1024 B
    if len(base) >= 1024:
        return bytes(base)
    # Insert a genfs proc entry list before range_trans + type_attr_map to exceed 1024 B cleanly
    parsed = selinux_policy._parse_v30(base)[1]
    tcount = len(parsed.types)
    tail_attr_len = sum(len(_ebitmap_bits(i)) for i in range(tcount))
    # genfs count is 8 bytes before type_attr_map (genfs=0, range_trans=0)
    split = len(base) - tail_attr_len - 8
    genfs = bytearray(struct.pack("<I", 1))
    genfs += struct.pack("<I", 4) + b"proc"
    entries = 16
    genfs += struct.pack("<I", entries)
    for idx in range(entries):
        p = f"/entry_{idx:02d}_padding_for_min_size".encode()
        genfs += struct.pack("<I", len(p)) + p + struct.pack("<I", 2)
        genfs += struct.pack("<III", 1, 1, 2) + _mls_range(1)
    rebuilt = bytes(base[:split]) + bytes(genfs) + struct.pack("<I", 0) + bytes(base[len(base) - tail_attr_len :])
    assert len(rebuilt) >= 1024
    validate_sepolicy(rebuilt)
    return rebuilt


# ------------------------------------------------------------------ Binary v30 parser & extender tests


def test_synthetic_v30_extend_is_valid_and_idempotent() -> None:
    stock = _build_synthetic_v30(cond_nodes=1)
    validate_sepolicy(stock)
    ext1 = extend_sepolicy(stock)
    ext2 = extend_sepolicy(ext1)
    assert ext1 != stock
    assert len(ext1) == len(stock) + 3 * 12
    assert ext2 == ext1

    # When one of the three su rules already exists with partial bits, it updates in place (no duplicate key)
    partial = _build_synthetic_v30(av_entries=[(3, 1, 1, 1, 1), (4, 2, 2, 1, 0x1)])
    ext_partial = extend_sepolicy(partial)
    assert len(ext_partial) == len(partial) + 2 * 12
    assert extend_sepolicy(ext_partial) == ext_partial


def test_rejects_hostile_and_corrupt_sepolicy_inputs() -> None:
    stock = _build_synthetic_v30()

    with pytest.raises(TypeError):
        validate_sepolicy("not-bytes")  # type: ignore[arg-type]

    with pytest.raises(PolicyFormatError, match="empty"):
        validate_sepolicy(b"")

    with pytest.raises(PolicyFormatError, match="exceeds"):
        validate_sepolicy(b"\x00" * (SEPOLICY_MAX_BYTES + 1))

    # Wrong magic
    bad_magic = b"\x00\x00\x00\x00" + stock[4:]
    with pytest.raises(PolicyFormatError, match="magic"):
        extend_sepolicy(bad_magic)

    # Modular policy header instead of kernel "SE Linux"
    mod_hdr = struct.pack("<II", SEPOLICY_MAGIC, 15) + b"SE Linux Module" + stock[16:]
    with pytest.raises(PolicyFormatError, match="header"):
        extend_sepolicy(mod_hdr)

    # Wrong version (29 and 31)
    for bad_ver in (29, 31):
        bad_v = bytearray(stock)
        struct.pack_into("<I", bad_v, 16, bad_ver)
        with pytest.raises(PolicyFormatError, match="version"):
            extend_sepolicy(bad_v)

    # MLS disabled
    no_mls = bytearray(stock)
    struct.pack_into("<I", no_mls, 20, 0)
    with pytest.raises(PolicyFormatError, match="MLS"):
        extend_sepolicy(no_mls)

    # 1-byte trailing garbage past EOF
    with pytest.raises(PolicyFormatError, match="trailing bytes"):
        validate_sepolicy(stock + b"\x00")

    # Truncation at multiple points across header, symtabs, avtab, and type_attr_map
    for cut in (4, 15, 31, 80, len(stock) // 2, len(stock) - 12, len(stock) - 1):
        with pytest.raises(PolicyFormatError, match="truncated"):
            validate_sepolicy(stock[:cut])

    # Duplicate te_avtab key
    dup_av = _build_synthetic_v30(av_entries=[(3, 1, 1, 1, 1), (3, 1, 1, 1, 2)])
    with pytest.raises(PolicyFormatError, match="duplicate avtab"):
        validate_sepolicy(dup_av)

    # Corrupt ebitmap (mapunit != 64 and zero bitmask word)
    bad_eb = bytearray(stock)
    struct.pack_into("<I", bad_eb, 32, 32)
    with pytest.raises(PolicyFormatError, match="mapunit"):
        validate_sepolicy(bad_eb)

    zero_eb = bytearray(stock)
    struct.pack_into("<Q", zero_eb, 48, 0)
    with pytest.raises(PolicyFormatError, match="zero bitmask"):
        validate_sepolicy(zero_eb)

    # Missing su type or setenforce permission
    with pytest.raises(PolicyFormatError, match="missing required symbol"):
        validate_sepolicy(_build_synthetic_v30(include_su=False))
    with pytest.raises(PolicyFormatError, match="missing permission"):
        validate_sepolicy(_build_synthetic_v30(include_setenforce_perm=False))


@pytest.mark.skipif(not REAL_N3_SEPOLICY.is_file(), reason="pulled N3 precompiled_sepolicy fixture not on disk")
def test_real_n3_precompiled_sepolicy_parses_to_eof_and_is_idempotent() -> None:
    stock = REAL_N3_SEPOLICY.read_bytes()
    validate_sepolicy(stock)
    ext1 = extend_sepolicy(stock)
    ext2 = extend_sepolicy(ext1)
    assert len(ext1) == len(stock) + 3 * 12
    assert ext2 == ext1


def test_validatetrans_and_constraints_match_kernel_read_cons_helper() -> None:
    # Valid constraint (permissions=0x2, RPN: ATTR NOT NAMES AND -> depth 0->0->1->0)
    cnode = _cons_node(
        0x2,
        [
            (4, 1, 1, b""),  # CEXPR_ATTR (u1 == u2)
            (1, 0, 0, b""),  # CEXPR_NOT
            (5, 4, 1, _cexpr_names_payload(2)),  # CEXPR_NAMES (t1 == {init})
            (2, 0, 0, b""),  # CEXPR_AND
        ],
    )
    # Valid (mls)validatetrans: leading permissions u32 == 0, CEXPR_XTARGET (0x10) allowed!
    vnode = _cons_node(
        0,
        [
            (4, 32, 1, b""),  # CEXPR_ATTR (l1 == l2)
            (5, 4 | 0x10, 1, _cexpr_names_payload(1)),  # CEXPR_NAMES with CEXPR_XTARGET (t3)
            (3, 0, 0, b""),  # CEXPR_OR
        ],
    )
    rich = _build_synthetic_v30(
        cond_nodes=1,
        file_constraints=[cnode],
        file_validatetrans=[vnode],
        full_tail_sections=True,
    )
    validate_sepolicy(rich)
    ext = extend_sepolicy(rich)
    assert len(ext) == len(rich) + 3 * 12
    assert extend_sepolicy(ext) == ext

    # Hostile 1: omitting the leading permissions u32 on validatetrans (old bug) must fail closed
    broken_1word_vnode = vnode[4:]
    with pytest.raises(PolicyFormatError):
        validate_sepolicy(_build_synthetic_v30(file_validatetrans=[broken_1word_vnode]))

    # Hostile 2: CEXPR_XTARGET (0x10) inside a regular constraint is rejected by kernel read_cons_helper
    bad_xtarget_cons = _cons_node(0x1, [(5, 4 | 0x10, 1, _cexpr_names_payload(1))])
    with pytest.raises(PolicyFormatError, match="CEXPR_XTARGET"):
        validate_sepolicy(_build_synthetic_v30(file_constraints=[bad_xtarget_cons]))

    # Hostile 3: unbalanced RPN expression (depth != 0) and RPN stack overflow (> CEXPR_MAXDEPTH=5)
    unbalanced = _cons_node(0, [(4, 1, 1, b""), (4, 2, 1, b"")])
    with pytest.raises(PolicyFormatError, match="unbalanced"):
        validate_sepolicy(_build_synthetic_v30(file_validatetrans=[unbalanced]))

    overflow = _cons_node(0, [(4, 1, 1, b"")] * 6 + [(2, 0, 0, b"")] * 5)
    with pytest.raises(PolicyFormatError, match="max depth"):
        validate_sepolicy(_build_synthetic_v30(file_validatetrans=[overflow]))

    # Hostile 4: empty te_avtab (kernel avtab_read rejects nel == 0)
    with pytest.raises(PolicyFormatError, match="te_avtab is empty"):
        validate_sepolicy(_build_synthetic_v30(av_entries=[]))

    # If real N3 precompiled_sepolicy is on disk, also inject a validatetrans rule into class 1 and prove EOF parse!
    if REAL_N3_SEPOLICY.is_file():
        real = REAL_N3_SEPOLICY.read_bytes()
        r = selinux_policy._Reader(real)
        r.u32()
        hlen = r.u32()
        r.take(hlen)
        r.take(16)
        r.ebitmap()
        r.ebitmap()
        _, com_nel = r.u32(), r.u32()
        for _ in range(com_nel):
            klen, _, _, p_nel = r.u32(), r.u32(), r.u32(), r.u32()
            r.take(klen)
            for _ in range(p_nel):
                plen, _ = r.u32(), r.u32()
                r.take(plen)
        r.u32()
        r.u32()  # cls_nprim, cls_nel -> first class starts here
        klen, comlen, _, _, p_nel, ncons = r.u32(), r.u32(), r.u32(), r.u32(), r.u32(), r.u32()
        r.take(klen + comlen)
        for _ in range(p_nel):
            plen, _ = r.u32(), r.u32()
            r.take(plen)
        selinux_policy._read_cons_helper(r, ncons, allow_xtarget=False, what="constraint")
        nval_pos = r.o
        assert struct.unpack_from("<I", real, nval_pos)[0] == 0
        mutated_real = real[:nval_pos] + struct.pack("<I", 1) + vnode + real[nval_pos + 4 :]
        validate_sepolicy(mutated_real)
        ext_mut = extend_sepolicy(mutated_real)
        assert extend_sepolicy(ext_mut) == ext_mut


# ------------------------------------------------------------------ DeviceController & CLI state-machine tests


class FakeSelinuxDevice:
    """Simulates N3 ADB responses for SELinux inspection, staging, ctl.loadrc, and fault injection."""

    def __init__(
        self,
        *,
        product: str = "e3t_zv300",
        ext_ver: str = "01.00.09.00",
        build: str = "29024",
        uid: str = "0",
        policy_bytes: bytes | None = None,
        policy_is_symlink: bool = False,
        tmp_is_symlink: bool = False,
        scratch_context: str = "u:object_r:system_data_file:s0",
        tamper_staged_sha: bool = False,
        load_succeeds: bool = True,
        setenforce0_succeeds: bool = True,
        setenforce1_succeeds: bool = True,
        unload_succeeds: bool = True,
        adb_down: bool = False,
        selinuxfs_ok: bool = True,
        enforce_read_err: str = "cat: /sys/fs/selinux/enforce: Permission denied",
    ) -> None:
        self.product = product
        self.ext_ver = ext_ver
        self.build = build
        self.uid = uid
        self.stock_policy = policy_bytes if policy_bytes is not None else _build_device_sized_v30()
        self.policy_is_symlink = policy_is_symlink
        self.tmp_is_symlink = tmp_is_symlink
        self.scratch_context = scratch_context
        self.tamper_staged_sha = tamper_staged_sha
        self.load_succeeds = load_succeeds
        self.setenforce0_succeeds = setenforce0_succeeds
        self.setenforce1_succeeds = setenforce1_succeeds
        self.unload_succeeds = unload_succeeds
        self.adb_down = adb_down
        self.selinuxfs_ok = selinuxfs_ok
        self.enforce_read_err = enforce_read_err

        self.extended_loaded = False
        self.enforcing = True
        self.trigger_prop = "0"
        self.loaded_rcs: list[tuple[str, str]] = []  # (nonce, target_copy_path)
        self.remote_files: dict[str, bytes] = {}
        self.stage_exists = False
        self.commands: list[str] = []

    def _cp(self, rc: int = 0, out: str = "", err: str = "") -> subprocess.CompletedProcess[str]:
        return subprocess.CompletedProcess(["adb"], rc, out, err)

    def adb(self, *args: str, timeout: float = 15.0) -> subprocess.CompletedProcess[str]:
        del timeout
        self.commands.append("adb " + " ".join(args))
        if self.adb_down:
            return self._cp(1, "", "error: no devices/emulators found")
        if args[0] == "pull":
            _, remote, local = args
            assert remote == "/vendor/etc/selinux/precompiled_sepolicy"
            Path(local).write_bytes(self.stock_policy)
            return self._cp(0)
        if args[0] == "push":
            _, local, remote = args
            data = Path(local).read_bytes()
            if remote.endswith("/policy.rc"):
                assert b"\r" not in data, "Windows CRLF leaked into Android init policy.rc!"
            self.remote_files[remote] = data
            return self._cp(0)
        return self._cp(0)

    def shell(self, cmd: str, timeout: float = 15.0) -> subprocess.CompletedProcess[str]:
        del timeout
        self.commands.append(cmd)
        if self.adb_down:
            return self._cp(255, "", "adb: device offline")

        # Compatibility probe from compat.py
        if "ro.product.device" in cmd and "FW0=" in cmd:
            out = (
                f"DEV={self.product}\n"
                f"FW0={self.ext_ver}\n"
                f"FW1={self.ext_ver}\n"
                f"FW2={self.build}\n"
                f"FW3={self.build}\n"
            )
            return self._cp(0, out)

        # query_selinux_mode probe
        if "NO_SELINUXFS" in cmd and "VAL:%s" in cmd:
            if self.uid != "0":
                return self._cp(0, "NOT_ROOT\n")
            if not self.selinuxfs_ok:
                return self._cp(0, "NO_SELINUXFS\n")
            if not self.extended_loaded and self.enforcing:
                return self._cp(0, f"ERR:{self.enforce_read_err}\n")
            return self._cp(0, f"VAL:{'1' if self.enforcing else '0'}\n")

        # _pull_stock_sepolicy metadata probe
        if "/vendor/etc/selinux/precompiled_sepolicy" in cmd and "BAD_FILE" in cmd:
            if self.policy_is_symlink:
                return self._cp(0, "BAD_FILE\n")
            h = hashlib.sha256(self.stock_policy).hexdigest()
            return self._cp(0, f"OK:{len(self.stock_policy)}:  {h}  precompiled_sepolicy\n")

        # Scratch symlink / mkdir check
        if "echo SYMLINK" in cmd:
            if self.tmp_is_symlink:
                return self._cp(1, "SYMLINK\n")
            return self._cp(0)

        if cmd.startswith("ls -Zd "):
            return self._cp(0, f"{self.scratch_context} {DEVICE_SCRATCH}\n")

        # Stage creation
        stage_dir = f"{DEVICE_SCRATCH}/selinux_stage"
        if f"mkdir {stage_dir}" in cmd:
            if self.tmp_is_symlink:
                return self._cp(2)
            self.stage_exists = True
            return self._cp(0)

        # Stage SHA-256 verification
        if cmd.startswith("[ ! -L /data/local/tmp ]") and 'printf "SHA:%s|%s\\n"' in cmd:
            if not self.stage_exists:
                return self._cp(1)
            pol = self.remote_files.get(f"{stage_dir}/policy", b"")
            rc_b = self.remote_files.get(f"{stage_dir}/policy.rc", b"")
            hp = "0" * 64 if self.tamper_staged_sha else hashlib.sha256(pol).hexdigest()
            hr = hashlib.sha256(rc_b).hexdigest()
            return self._cp(0, f"SHA:{hp}  policy|{hr}  policy.rc\n")

        # ctl.loadrc registration
        if "setprop ctl.loadrc" in cmd:
            self.trigger_prop = "0"
            rc_text = self.remote_files[f"{stage_dir}/policy.rc"].decode("ascii")
            m = re.fullmatch(
                r"on property:debug\.odji\.sepolicy=([0-9a-f]{16})\n"
                r"    copy (/data/local/tmp/odji/selinux_stage/policy) /sys/fs/selinux/load\n",
                rc_text,
            )
            assert m is not None, f"malformed policy.rc: {rc_text!r}"
            self.loaded_rcs.append((m.group(1), m.group(2)))
            return self._cp(0)

        # Trigger nonce write (simulates Android init firing ALL matching registered actions!)
        if cmd.startswith("setprop debug.odji.sepolicy ") and "rm -rf" not in cmd:
            val = cmd.split()[-1]
            self.trigger_prop = val
            matching = [p for nonce, p in self.loaded_rcs if nonce == val]
            assert len(matching) == 1, f"expected unique nonce match, got {len(matching)}"
            pol_bytes = self.remote_files[matching[0]]
            validate_sepolicy(pol_bytes)
            is_ext = len(pol_bytes) > len(self.stock_policy)
            if is_ext and self.load_succeeds:
                self.extended_loaded = True
            elif not is_ext and self.unload_succeeds:
                self.extended_loaded = False
            return self._cp(0)

        # Cleanup in finally
        if f"rm -rf {stage_dir}" in cmd:
            self.trigger_prop = "0"
            self.stage_exists = False
            self.remote_files.pop(f"{stage_dir}/policy", None)
            self.remote_files.pop(f"{stage_dir}/policy.rc", None)
            return self._cp(0)

        if cmd == "setenforce 0":
            if not self.extended_loaded:
                return self._cp(1, "", "setenforce: Couldn't set enforcing status to '0': Permission denied")
            if not self.setenforce0_succeeds:
                return self._cp(1, "", "setenforce: failed")
            self.enforcing = False
            return self._cp(0)

        if cmd == "setenforce 1":
            if not self.extended_loaded:
                return self._cp(1, "", "setenforce: Permission denied")
            if not self.setenforce1_succeeds:
                return self._cp(1, "", "setenforce: refused")
            self.enforcing = True
            return self._cp(0)

        return self._cp(0)


def _make_controller(fake: FakeSelinuxDevice, monkeypatch: pytest.MonkeyPatch) -> DeviceController:
    ctl = DeviceController(StreamConfig(auto_enable_adb=False))
    monkeypatch.setattr(ctl, "adb", fake.adb)
    monkeypatch.setattr(ctl, "shell", fake.shell)
    monkeypatch.setattr("openn3display.device.time.sleep", lambda _s: None)
    return ctl


def test_enable_then_disable_round_trip_and_unique_nonces(monkeypatch: pytest.MonkeyPatch) -> None:
    fake = FakeSelinuxDevice()
    ctl = _make_controller(fake, monkeypatch)

    ok0, mode0, _ = ctl.query_selinux_mode()
    assert ok0 and mode0 == "Enforcing"

    ok_en, msg_en = ctl.enable_runtime_permissive()
    assert ok_en, msg_en
    assert not fake.enforcing and fake.extended_loaded
    assert not fake.stage_exists and fake.trigger_prop == "0"

    # Idempotent second enable loads nothing new
    before_loads = len(fake.loaded_rcs)
    ok_en2, _ = ctl.enable_runtime_permissive()
    assert ok_en2 and len(fake.loaded_rcs) == before_loads

    ok_dis, msg_dis = ctl.disable_runtime_permissive()
    assert ok_dis, msg_dis
    assert fake.enforcing and not fake.extended_loaded
    assert not fake.stage_exists and fake.trigger_prop == "0"
    assert len(fake.loaded_rcs) == 2
    assert fake.loaded_rcs[0][0] != fake.loaded_rcs[1][0]

    # Idempotent second disable touches nothing
    ok_dis2, _ = ctl.disable_runtime_permissive()
    assert ok_dis2 and len(fake.loaded_rcs) == 2


def test_refuses_stale_0900_text_on_1000_build_and_other_targets(monkeypatch: pytest.MonkeyPatch) -> None:
    for kw in (
        {"product": "e3t_zv902", "build": "32055"},
        {"product": "e3t_zv300", "ext_ver": "01.00.09.00", "build": "32056"},
        {"product": "e3t_zv300", "ext_ver": "01.00.09.00", "build": "38448"},
        {"product": "e3t_zv300", "ext_ver": "", "build": ""},  # unknown firmware must fail closed!
        {"uid": "2000"},
        {"selinuxfs_ok": False},
    ):
        for method_name in ("enable_runtime_permissive", "disable_runtime_permissive"):
            fake = FakeSelinuxDevice(**kw)
            ctl = _make_controller(fake, monkeypatch)
            ok, msg = getattr(ctl, method_name)()
            assert not ok, (method_name, kw, msg)
            assert not fake.loaded_rcs and not fake.stage_exists
            assert not any(
                "pull" in c or "push" in c or "ctl.loadrc" in c or "setprop" in c
                for c in fake.commands
            )


def test_adb_offline_is_never_misreported_as_enforcing(monkeypatch: pytest.MonkeyPatch) -> None:
    fake = FakeSelinuxDevice(adb_down=True)
    ctl = _make_controller(fake, monkeypatch)
    ok, mode, detail = ctl.query_selinux_mode()
    assert not ok and mode == "unknown" and "ADB query failed" in detail

    # Non-EACCES read failure (e.g. EIO) must ALSO fail closed instead of pretending stock Enforcing
    fake_io = FakeSelinuxDevice(enforce_read_err="cat: /sys/fs/selinux/enforce: Input/output error")
    ctl_io = _make_controller(fake_io, monkeypatch)
    ok_io, mode_io, detail_io = ctl_io.query_selinux_mode()
    assert not ok_io and mode_io == "unknown" and "Input/output error" in detail_io


def test_disable_never_unloads_policy_if_setenforce1_fails(monkeypatch: pytest.MonkeyPatch) -> None:
    """Anti-lockout invariant: su must not drop its own setenforce rule while still Permissive."""
    fake = FakeSelinuxDevice(setenforce1_succeeds=False)
    ctl = _make_controller(fake, monkeypatch)
    assert ctl.enable_runtime_permissive()[0]
    loads_after_enable = len(fake.loaded_rcs)

    ok_dis, msg = ctl.disable_runtime_permissive()
    assert not ok_dis and "while still Permissive" in msg
    assert fake.extended_loaded  # stock policy was NOT loaded over Permissive!
    assert len(fake.loaded_rcs) == loads_after_enable


def test_enable_rolls_back_extended_policy_if_setenforce0_fails(monkeypatch: pytest.MonkeyPatch) -> None:
    fake = FakeSelinuxDevice(setenforce0_succeeds=False)
    ctl = _make_controller(fake, monkeypatch)
    ok, msg = ctl.enable_runtime_permissive()
    assert not ok and "setenforce 0" in msg
    assert fake.enforcing and not fake.extended_loaded
    assert not fake.stage_exists


def test_hostile_device_faults_fail_closed_and_always_clean_stage(monkeypatch: pytest.MonkeyPatch) -> None:
    # 1. Symlink at /vendor/etc/selinux/precompiled_sepolicy
    f_sym = FakeSelinuxDevice(policy_is_symlink=True)
    assert not _make_controller(f_sym, monkeypatch).enable_runtime_permissive()[0]
    assert not f_sym.stage_exists

    # 2. Symlink at /data/local/tmp or /data/local/tmp/odji
    f_tmp = FakeSelinuxDevice(tmp_is_symlink=True)
    ok_tmp, msg_tmp = _make_controller(f_tmp, monkeypatch).enable_runtime_permissive()
    assert not ok_tmp and "symlink" in msg_tmp
    assert not f_tmp.stage_exists

    # 3. Corrupt policy on /vendor (>= 1024 B garbage) -> rejected before staging!
    f_bad = FakeSelinuxDevice(policy_bytes=b"X" * 2048)
    ok_bad, msg_bad = _make_controller(f_bad, monkeypatch).enable_runtime_permissive()
    assert not ok_bad and "invalid stock policy" in msg_bad
    assert not f_bad.loaded_rcs and not f_bad.stage_exists

    # 4. Staged file SHA-256 mismatch -> rejected before ctl.loadrc, stage cleaned in finally!
    f_sha = FakeSelinuxDevice(tamper_staged_sha=True)
    ok_sha, msg_sha = _make_controller(f_sha, monkeypatch).enable_runtime_permissive()
    assert not ok_sha and "SHA-256 mismatch" in msg_sha
    assert not f_sha.loaded_rcs and not f_sha.stage_exists

    # 5. shell_data_file label on scratch -> refused over ADB before staging, zero DUML calls!
    f_lbl = FakeSelinuxDevice(scratch_context="u:object_r:shell_data_file:s0")
    ok_lbl, msg_lbl = _make_controller(f_lbl, monkeypatch).enable_runtime_permissive()
    assert not ok_lbl and "shell_data_file" in msg_lbl
    assert not f_lbl.loaded_rcs and not f_lbl.stage_exists

    # 6. disable switches back to Enforcing even if stock policy pull fails afterwards
    f_dis = FakeSelinuxDevice()
    ctl_dis = _make_controller(f_dis, monkeypatch)
    assert ctl_dis.enable_runtime_permissive()[0]
    f_dis.policy_is_symlink = True
    ok_df, msg_df = ctl_dis.disable_runtime_permissive()
    assert not ok_df and "SELinux is Enforcing" in msg_df
    assert f_dis.enforcing

    # 7. init fails to load policy -> times out cleanly, stage cleaned in finally!
    clock = [0.0]

    def fake_mono() -> float:
        clock[0] += 2.0
        return clock[0]

    f_load = FakeSelinuxDevice(load_succeeds=False)
    ctl_load = _make_controller(f_load, monkeypatch)
    monkeypatch.setattr("openn3display.device.time.monotonic", fake_mono)
    ok_l, msg_l = ctl_load.enable_runtime_permissive()
    assert not ok_l and "Timed out" in msg_l
    assert not f_load.stage_exists and f_load.trigger_prop == "0"


def test_cli_selinux_subcommand_and_default_isolation(
    monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    fake = FakeSelinuxDevice()

    def make_dev(cfg: StreamConfig, on_log: Any = None) -> DeviceController:
        ctl = DeviceController(cfg, on_log=on_log)
        monkeypatch.setattr(ctl, "adb", fake.adb)
        monkeypatch.setattr(ctl, "shell", fake.shell)
        return ctl

    monkeypatch.setattr("openn3display.cli.DeviceController", make_dev)
    monkeypatch.setattr("openn3display.device.time.sleep", lambda _s: None)

    assert cli.main(["selinux", "status"]) == 0
    assert "SELinux: Enforcing" in capsys.readouterr().out
    assert cli.main(["selinux", "enable"]) == 0
    assert "OK:" in capsys.readouterr().out
    assert cli.main(["selinux", "status"]) == 0
    assert "SELinux: Permissive" in capsys.readouterr().out
    assert cli.main(["selinux", "disable"]) == 0
    assert "OK:" in capsys.readouterr().out

    # Static isolation check: no other module in src/openn3display calls enable_runtime_permissive
    src_dir = REPO / "src" / "openn3display"
    callers = {
        p.name
        for p in src_dir.rglob("*.py")
        if "enable_runtime_permissive" in p.read_text(encoding="utf-8")
    }
    assert callers == {"device.py", "cli.py"}
