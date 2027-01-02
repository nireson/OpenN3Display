# SPDX-License-Identifier: GPL-3.0-or-later
"""Pure-Python Linux kernel binary SELinux policy (v30) validator and extender.

Validates the complete binary ``policydb`` v30 structure used by DJI Goggles N3
(Android 9, Linux 5.4, MLS enabled) from byte 0 to exact EOF without requiring
host ``gcc`` or ``libsepol``, and adds the three ``AVTAB_ALLOWED`` rules needed
for opt-in RAM-only runtime policy control over root ADB (``su``):

- ``allow su kernel:security { setenforce }``
- ``allow su selinuxfs:file { open read write getattr }``
- ``allow su selinuxfs:dir { search read open getattr }``
"""

from __future__ import annotations

from dataclasses import dataclass
import struct

SEPOLICY_MAGIC = 0xF97CFF8C
SEPOLICY_HEADER = b"SE Linux"
SEPOLICY_VERSION = 30
SEPOLICY_CONFIG_MLS = 0x1
SEPOLICY_SYM_NUM = 8
SEPOLICY_OCON_NUM = 7
SEPOLICY_MIN_BYTES = 1024
SEPOLICY_MAX_BYTES = 8 * 1024 * 1024

_AVTAB_ALLOWED = 0x0001
_AVTAB_AV = 0x0007
_AVTAB_TYPE = 0x0070
_AVTAB_XPERMS = 0x0700
_AVTAB_ENABLED = 0x8000
_AVTAB_SPEC_ALL = _AVTAB_AV | _AVTAB_TYPE | _AVTAB_XPERMS
_CEXPR_MAXDEPTH = 5
_CEXPR_XTARGET = 0x10
_MAX_STR_BYTES = 4096
_MAX_TABLE_ENTRIES = 262144
_MAX_EBITMAP_NODES = 65536

REQUIRED_SU_ALLOW_RULES: tuple[tuple[str, str, str, tuple[str, ...]], ...] = (
    ("su", "kernel", "security", ("setenforce",)),
    ("su", "selinuxfs", "file", ("open", "read", "write", "getattr")),
    ("su", "selinuxfs", "dir", ("search", "read", "open", "getattr")),
)


class PolicyFormatError(ValueError):
    """Raised when a binary SELinux policy is truncated, malformed, or unsupported."""


@dataclass(frozen=True)
class _ParsedPolicy:
    classes: dict[str, tuple[int, dict[str, int]]]
    types: dict[str, int]
    av_offset: int
    av_nel: int
    av_end: int
    allowed_positions: dict[tuple[int, int, int], tuple[int, int]]


class _Reader:
    def __init__(self, buf: bytes) -> None:
        self.buf = buf
        self.o = 0
        self.n = len(buf)

    def _need(self, count: int) -> None:
        if count < 0 or self.o + count > self.n:
            raise PolicyFormatError(f"truncated SELinux policy at byte {self.o} (needed {count} bytes)")

    def u8(self) -> int:
        self._need(1)
        (val,) = struct.unpack_from("<B", self.buf, self.o)
        self.o += 1
        return val

    def u16(self) -> int:
        self._need(2)
        (val,) = struct.unpack_from("<H", self.buf, self.o)
        self.o += 2
        return val

    def u32(self) -> int:
        self._need(4)
        (val,) = struct.unpack_from("<I", self.buf, self.o)
        self.o += 4
        return val

    def u64(self) -> int:
        self._need(8)
        (val,) = struct.unpack_from("<Q", self.buf, self.o)
        self.o += 8
        return val

    def take(self, count: int) -> bytes:
        self._need(count)
        out = self.buf[self.o : self.o + count]
        self.o += count
        return out

    def key(self, length: int, what: str) -> str:
        if length == 0 or length > _MAX_STR_BYTES:
            raise PolicyFormatError(f"invalid {what} length {length}")
        raw = self.take(length)
        if b"\x00" in raw:
            raise PolicyFormatError(f"embedded NUL byte in {what}")
        try:
            return raw.decode("utf-8")
        except UnicodeDecodeError as exc:
            raise PolicyFormatError(f"non-UTF-8 {what}") from exc

    def ebitmap(self) -> None:
        mapunit = self.u32()
        highbit = self.u32()
        count = self.u32()
        if mapunit != 64:
            raise PolicyFormatError(f"invalid ebitmap mapunit {mapunit} (expected 64)")
        if (highbit & 63) != 0:
            raise PolicyFormatError(f"unaligned ebitmap highbit {highbit}")
        if count == 0:
            if highbit != 0:
                raise PolicyFormatError(f"empty ebitmap has non-zero highbit {highbit}")
            return
        if highbit == 0 or count > highbit // 64 or count > _MAX_EBITMAP_NODES:
            raise PolicyFormatError(f"invalid ebitmap count {count} for highbit {highbit}")
        prev_start = -1
        for _ in range(count):
            startbit = self.u32()
            word = self.u64()
            if (startbit & 63) != 0 or startbit + 64 > highbit:
                raise PolicyFormatError(f"invalid ebitmap startbit {startbit} (highbit {highbit})")
            if word == 0:
                raise PolicyFormatError("ebitmap node has zero bitmask")
            if prev_start >= 0 and startbit <= prev_start:
                raise PolicyFormatError("ebitmap startbits are not strictly increasing")
            prev_start = startbit
        if prev_start + 64 != highbit:
            raise PolicyFormatError(f"ebitmap last node {prev_start} does not match highbit {highbit}")

    def mls_level(self) -> None:
        sens = self.u32()
        if sens == 0:
            raise PolicyFormatError("invalid MLS sensitivity 0")
        self.ebitmap()

    def mls_range(self) -> None:
        items = self.u32()
        if items not in (1, 2):
            raise PolicyFormatError(f"invalid MLS range item count {items}")
        s0 = self.u32()
        s1 = self.u32() if items == 2 else s0
        if s0 == 0 or s1 == 0:
            raise PolicyFormatError("invalid MLS range sensitivity 0")
        self.ebitmap()
        if items == 2:
            self.ebitmap()

    def context(self, user_nprim: int, role_nprim: int, type_nprim: int) -> None:
        user = self.u32()
        role = self.u32()
        ctype = self.u32()
        if (
            user == 0 or user > user_nprim
            or role == 0 or role > role_nprim
            or ctype == 0 or ctype > type_nprim
        ):
            raise PolicyFormatError(f"invalid context IDs ({user}, {role}, {ctype})")
        self.mls_range()


def _check_count(nel: int, what: str) -> None:
    if nel > _MAX_TABLE_ENTRIES:
        raise PolicyFormatError(f"{what} entry count {nel} exceeds limit {_MAX_TABLE_ENTRIES}")


def _read_cons_helper(r: _Reader, ncons: int, *, allow_xtarget: bool, what: str) -> None:
    """Parse ``ncons`` kernel ``constraint_node`` items (``read_cons_helper`` in ``policydb.c``)."""
    for _ in range(ncons):
        _cperms, nexpr = r.u32(), r.u32()
        if nexpr == 0 or nexpr > 1024:
            raise PolicyFormatError(f"invalid {what} expression count {nexpr}")
        depth = -1
        for _ in range(nexpr):
            etype, attr, _op = r.u32(), r.u32(), r.u32()
            if etype == 1:  # CEXPR_NOT
                if depth < 0:
                    raise PolicyFormatError(f"{what} CEXPR_NOT stack underflow")
            elif etype in (2, 3):  # CEXPR_AND, CEXPR_OR
                if depth < 1:
                    raise PolicyFormatError(f"{what} binary operator stack underflow")
                depth -= 1
            elif etype == 4:  # CEXPR_ATTR
                if depth >= _CEXPR_MAXDEPTH - 1:
                    raise PolicyFormatError(f"{what} expression exceeds max depth {_CEXPR_MAXDEPTH}")
                depth += 1
            elif etype == 5:  # CEXPR_NAMES
                if not allow_xtarget and (attr & _CEXPR_XTARGET):
                    raise PolicyFormatError(f"{what} CEXPR_XTARGET is only allowed in validatetrans")
                if depth >= _CEXPR_MAXDEPTH - 1:
                    raise PolicyFormatError(f"{what} expression exceeds max depth {_CEXPR_MAXDEPTH}")
                depth += 1
                r.ebitmap()
                # type_set_read (v29+ POLICYDB_VERSION_CONSTRAINT_NAMES): types, negset, flags
                r.ebitmap()
                r.ebitmap()
                r.u32()
            else:
                raise PolicyFormatError(f"invalid {what} expr_type {etype}")
        if depth != 0:
            raise PolicyFormatError(f"unbalanced {what} RPN expression (final depth {depth})")


def _read_avtab_item(
    r: _Reader,
    type_nprim: int,
    cls_nprim: int,
    seen: set[tuple[int, ...]] | None,
) -> tuple[int, int, int, int, int, int]:
    pos = r.o
    st = r.u16()
    tt = r.u16()
    tc = r.u16()
    spec = r.u16()
    if st == 0 or st > type_nprim or tt == 0 or tt > type_nprim or tc == 0 or tc > cls_nprim:
        raise PolicyFormatError(f"avtab entry ({st}, {tt}, {tc}) out of bounds")
    if (spec & ~(_AVTAB_SPEC_ALL | _AVTAB_ENABLED)) != 0:
        raise PolicyFormatError(f"avtab entry has unknown specified bits {spec:#x}")
    core_spec = spec & _AVTAB_SPEC_ALL
    if core_spec == 0 or (core_spec & (core_spec - 1)) != 0:
        raise PolicyFormatError(f"avtab entry must specify exactly one rule kind ({spec:#x})")
    if core_spec & _AVTAB_XPERMS:
        xp_spec = r.u8()
        xp_drv = r.u8()
        r.take(32)
        if seen is not None:
            xkey = (st, tt, tc, core_spec, xp_spec, xp_drv)
            if xkey in seen:
                raise PolicyFormatError(f"duplicate avtab xperms key {xkey}")
            seen.add(xkey)
        return pos, st, tt, tc, spec, 0
    datum = r.u32()
    if (core_spec & _AVTAB_TYPE) and (datum == 0 or datum > type_nprim):
        raise PolicyFormatError(f"avtab type transition target {datum} out of bounds")
    if seen is not None:
        akey = (st, tt, tc, core_spec)
        if akey in seen:
            raise PolicyFormatError(f"duplicate avtab key {akey}")
        seen.add(akey)
    return pos, st, tt, tc, spec, datum


def _parse_v30(data: bytes | bytearray | memoryview) -> tuple[bytes, _ParsedPolicy]:
    if not isinstance(data, (bytes, bytearray, memoryview)):
        raise TypeError(f"SELinux policy must be bytes-like, got {type(data).__name__}")
    raw = bytes(data)
    if not raw:
        raise PolicyFormatError("empty SELinux policy")
    if len(raw) > SEPOLICY_MAX_BYTES:
        raise PolicyFormatError(f"SELinux policy size {len(raw)} exceeds {SEPOLICY_MAX_BYTES} bytes")

    r = _Reader(raw)
    magic = r.u32()
    if magic != SEPOLICY_MAGIC:
        raise PolicyFormatError(f"bad SELinux policy magic {magic:#010x}")
    hlen = r.u32()
    if hlen != len(SEPOLICY_HEADER) or r.take(hlen) != SEPOLICY_HEADER:
        raise PolicyFormatError("unsupported SELinux policy header (expected kernel 'SE Linux' image)")

    vers = r.u32()
    if vers != SEPOLICY_VERSION:
        raise PolicyFormatError(f"unsupported SELinux policy version {vers} (expected {SEPOLICY_VERSION})")
    cfg = r.u32()
    if (cfg & SEPOLICY_CONFIG_MLS) == 0:
        raise PolicyFormatError("SELinux policy does not have MLS enabled")
    sym_num = r.u32()
    ocon_num = r.u32()
    if sym_num != SEPOLICY_SYM_NUM or ocon_num != SEPOLICY_OCON_NUM:
        raise PolicyFormatError(f"unexpected SELinux table counts sym={sym_num} ocon={ocon_num}")

    # policycaps and permissive_map
    r.ebitmap()
    r.ebitmap()

    # 0: SYM_COMMONS
    com_nprim, com_nel = r.u32(), r.u32()
    _check_count(com_nel, "commons")
    commons: dict[str, dict[str, int]] = {}
    seen_com_ids: set[int] = set()
    for _ in range(com_nel):
        klen, val, p_nprim, p_nel = r.u32(), r.u32(), r.u32(), r.u32()
        if val == 0 or val > com_nprim or val in seen_com_ids:
            raise PolicyFormatError(f"invalid common value {val}")
        seen_com_ids.add(val)
        if p_nprim > 32 or p_nel > 32:
            raise PolicyFormatError(f"common permission count {p_nel}/{p_nprim} exceeds 32")
        ckey = r.key(klen, "common name")
        if ckey in commons:
            raise PolicyFormatError(f"duplicate common {ckey!r}")
        cperms: dict[str, int] = {}
        for _ in range(p_nel):
            plen, pval = r.u32(), r.u32()
            pname = r.key(plen, "common permission")
            if pval == 0 or pval > p_nprim or pname in cperms or pval in cperms.values():
                raise PolicyFormatError(f"invalid permission {pname!r}={pval} in common {ckey!r}")
            cperms[pname] = pval
        commons[ckey] = cperms

    # 1: SYM_CLASSES
    cls_nprim, cls_nel = r.u32(), r.u32()
    if cls_nprim == 0 or cls_nprim > 0xFFFF or cls_nel == 0 or cls_nel > cls_nprim:
        raise PolicyFormatError(f"invalid class table bounds {cls_nel}/{cls_nprim}")
    classes: dict[str, tuple[int, dict[str, int]]] = {}
    seen_cls_ids: set[int] = set()
    for _ in range(cls_nel):
        klen, comlen, val, p_nprim, p_nel, ncons = r.u32(), r.u32(), r.u32(), r.u32(), r.u32(), r.u32()
        if val == 0 or val > cls_nprim or val in seen_cls_ids:
            raise PolicyFormatError(f"invalid class value {val}")
        if p_nprim > 32 or p_nel > 32 or ncons > 1024:
            raise PolicyFormatError(f"invalid class header counts p={p_nel}/{p_nprim} cons={ncons}")
        seen_cls_ids.add(val)
        key = r.key(klen, "class name")
        if key in classes:
            raise PolicyFormatError(f"duplicate class {key!r}")
        perms: dict[str, int] = {}
        if comlen > 0:
            comkey = r.key(comlen, "class common reference")
            if comkey not in commons:
                raise PolicyFormatError(f"class {key!r} references unknown common {comkey!r}")
            perms.update(commons[comkey])
        for _ in range(p_nel):
            plen, pval = r.u32(), r.u32()
            pname = r.key(plen, "class permission")
            if pval == 0 or pval > p_nprim or pname in perms or pval in perms.values():
                raise PolicyFormatError(f"invalid permission {pname!r}={pval} in class {key!r}")
            perms[pname] = pval
        _read_cons_helper(r, ncons, allow_xtarget=False, what="constraint")
        nval = r.u32()
        if nval > 1024:
            raise PolicyFormatError(f"invalid validatetrans count {nval}")
        _read_cons_helper(r, nval, allow_xtarget=True, what="validatetrans")
        # default_user, default_role, default_range (v27+), default_type (v28+)
        r.u32()
        r.u32()
        r.u32()
        r.u32()
        classes[key] = (val, perms)

    # 2: SYM_ROLES
    role_nprim, role_nel = r.u32(), r.u32()
    _check_count(role_nel, "roles")
    roles: set[str] = set()
    for _ in range(role_nel):
        klen, val, rbounds = r.u32(), r.u32(), r.u32()
        if val == 0 or val > role_nprim or rbounds > role_nprim:
            raise PolicyFormatError(f"invalid role value {val} (bounds {rbounds})")
        rname = r.key(klen, "role name")
        if rname in roles:
            raise PolicyFormatError(f"duplicate role {rname!r}")
        roles.add(rname)
        r.ebitmap()
        r.ebitmap()

    # 3: SYM_TYPES
    type_nprim, type_nel = r.u32(), r.u32()
    if type_nprim == 0 or type_nprim > 0xFFFF or type_nel == 0 or type_nel > _MAX_TABLE_ENTRIES:
        raise PolicyFormatError(f"invalid type table bounds {type_nel}/{type_nprim}")
    types: dict[str, int] = {}
    for _ in range(type_nel):
        klen, val, _props, tbounds = r.u32(), r.u32(), r.u32(), r.u32()
        if val == 0 or val > type_nprim or tbounds > type_nprim:
            raise PolicyFormatError(f"invalid type value {val} (bounds {tbounds})")
        tname = r.key(klen, "type name")
        if tname in types:
            raise PolicyFormatError(f"duplicate type {tname!r}")
        types[tname] = val

    # 4: SYM_USERS
    user_nprim, user_nel = r.u32(), r.u32()
    _check_count(user_nel, "users")
    users: set[str] = set()
    for _ in range(user_nel):
        klen, val, ubounds = r.u32(), r.u32(), r.u32()
        if val == 0 or val > user_nprim or ubounds > user_nprim:
            raise PolicyFormatError(f"invalid user value {val} (bounds {ubounds})")
        uname = r.key(klen, "user name")
        if uname in users:
            raise PolicyFormatError(f"duplicate user {uname!r}")
        users.add(uname)
        r.ebitmap()
        r.mls_range()
        r.mls_level()

    # 5: SYM_BOOLS
    bool_nprim, bool_nel = r.u32(), r.u32()
    _check_count(bool_nel, "booleans")
    bools: set[str] = set()
    for _ in range(bool_nel):
        val, _state, klen = r.u32(), r.u32(), r.u32()
        if val == 0 or val > bool_nprim:
            raise PolicyFormatError(f"invalid boolean value {val}")
        bname = r.key(klen, "boolean name")
        if bname in bools:
            raise PolicyFormatError(f"duplicate boolean {bname!r}")
        bools.add(bname)

    # 6: SYM_LEVELS
    _lvl_nprim, lvl_nel = r.u32(), r.u32()
    _check_count(lvl_nel, "levels")
    levels: set[str] = set()
    for _ in range(lvl_nel):
        klen, _isalias = r.u32(), r.u32()
        lname = r.key(klen, "level name")
        if lname in levels:
            raise PolicyFormatError(f"duplicate level {lname!r}")
        levels.add(lname)
        r.mls_level()

    # 7: SYM_CATS
    cat_nprim, cat_nel = r.u32(), r.u32()
    _check_count(cat_nel, "categories")
    cats: set[str] = set()
    for _ in range(cat_nel):
        klen, val, _isalias = r.u32(), r.u32(), r.u32()
        if val == 0 or val > cat_nprim:
            raise PolicyFormatError(f"invalid category value {val}")
        cname = r.key(klen, "category name")
        if cname in cats:
            raise PolicyFormatError(f"duplicate category {cname!r}")
        cats.add(cname)

    # te_avtab
    av_offset = r.o
    av_nel = r.u32()
    if av_nel == 0:
        raise PolicyFormatError("te_avtab is empty")
    _check_count(av_nel, "te_avtab")
    seen_av: set[tuple[int, ...]] = set()
    allowed_positions: dict[tuple[int, int, int], tuple[int, int]] = {}
    for _ in range(av_nel):
        pos, st, tt, tc, spec, datum = _read_avtab_item(r, type_nprim, cls_nprim, seen_av)
        if (spec & _AVTAB_SPEC_ALL) == _AVTAB_ALLOWED:
            allowed_positions[(st, tt, tc)] = (pos, datum)
    av_end = r.o

    # cond_list
    cond_nel = r.u32()
    _check_count(cond_nel, "cond_list")
    for _ in range(cond_nel):
        _cur_state, nexpr = r.u32(), r.u32()
        if nexpr == 0 or nexpr > 1024:
            raise PolicyFormatError(f"invalid conditional expression count {nexpr}")
        for _ in range(nexpr):
            expr_type, bool_val = r.u32(), r.u32()
            if expr_type == 0 or expr_type > 7:
                raise PolicyFormatError(f"invalid conditional expr_type {expr_type}")
            if bool_val > bool_nprim or (expr_type == 1 and bool_val == 0):
                raise PolicyFormatError(f"conditional boolean ID {bool_val} out of bounds")
        for _ in range(2):  # true_list, false_list
            c_av_nel = r.u32()
            _check_count(c_av_nel, "cond_av_list")
            for _ in range(c_av_nel):
                _read_avtab_item(r, type_nprim, cls_nprim, None)

    # role_trans (v26+: role, type, new_role, tclass)
    rt_nel = r.u32()
    _check_count(rt_nel, "role_trans")
    for _ in range(rt_nel):
        rt_role, rt_type, rt_new, rt_cls = r.u32(), r.u32(), r.u32(), r.u32()
        if (
            rt_role == 0 or rt_role > role_nprim
            or rt_type == 0 or rt_type > type_nprim
            or rt_new == 0 or rt_new > role_nprim
            or rt_cls == 0 or rt_cls > cls_nprim
        ):
            raise PolicyFormatError("role_trans IDs out of bounds")

    # role_allow
    ra_nel = r.u32()
    _check_count(ra_nel, "role_allow")
    for _ in range(ra_nel):
        ra_role, ra_new = r.u32(), r.u32()
        if ra_role == 0 or ra_role > role_nprim or ra_new == 0 or ra_new > role_nprim:
            raise PolicyFormatError("role_allow IDs out of bounds")

    # filename_trans (v25..v32: len, name, stype, ttype, tclass, otype)
    ft_nel = r.u32()
    _check_count(ft_nel, "filename_trans")
    for _ in range(ft_nel):
        nl = r.u32()
        r.key(nl, "filename_trans name")
        st, tt, tc, ot = r.u32(), r.u32(), r.u32(), r.u32()
        if (
            st == 0 or st > type_nprim
            or tt == 0 or tt > type_nprim
            or tc == 0 or tc > cls_nprim
            or ot == 0 or ot > type_nprim
        ):
            raise PolicyFormatError("filename_trans IDs out of bounds")

    # ocons[0..6]: ISID, FS, PORT, NETIF, NODE, FSUSE, NODE6
    for oc in range(SEPOLICY_OCON_NUM):
        oc_nel = r.u32()
        _check_count(oc_nel, f"ocon[{oc}]")
        for _ in range(oc_nel):
            if oc == 0:
                r.u32()
                r.context(user_nprim, role_nprim, type_nprim)
            elif oc in (1, 3):
                nl = r.u32()
                r.key(nl, "ocon name")
                r.context(user_nprim, role_nprim, type_nprim)
                r.context(user_nprim, role_nprim, type_nprim)
            elif oc == 2:
                r.u32()
                r.u32()
                r.u32()
                r.context(user_nprim, role_nprim, type_nprim)
            elif oc == 4:
                r.u32()
                r.u32()
                r.context(user_nprim, role_nprim, type_nprim)
            elif oc == 5:
                r.u32()
                nl = r.u32()
                r.key(nl, "fs_use fs name")
                r.context(user_nprim, role_nprim, type_nprim)
            elif oc == 6:
                r.take(32)
                r.context(user_nprim, role_nprim, type_nprim)

    # genfs
    gf_nel = r.u32()
    _check_count(gf_nel, "genfs")
    for _ in range(gf_nel):
        fl = r.u32()
        r.key(fl, "genfs fstype")
        cnel = r.u32()
        _check_count(cnel, "genfs contexts")
        for _ in range(cnel):
            pl = r.u32()
            r.key(pl, "genfs path")
            r.u32()
            r.context(user_nprim, role_nprim, type_nprim)

    # range_trans (MLS enabled)
    rng_nel = r.u32()
    _check_count(rng_nel, "range_trans")
    for _ in range(rng_nel):
        st, tt, tc = r.u32(), r.u32(), r.u32()
        if st == 0 or st > type_nprim or tt == 0 or tt > type_nprim or tc == 0 or tc > cls_nprim:
            raise PolicyFormatError("range_trans IDs out of bounds")
        r.mls_range()

    # type_attr_map (one ebitmap per primary type)
    for _ in range(type_nprim):
        r.ebitmap()

    if r.o != len(raw):
        raise PolicyFormatError(f"trailing bytes after SELinux policy end ({len(raw) - r.o} extra bytes)")

    return raw, _ParsedPolicy(
        classes=classes,
        types=types,
        av_offset=av_offset,
        av_nel=av_nel,
        av_end=av_end,
        allowed_positions=allowed_positions,
    )


def validate_sepolicy(data: bytes | bytearray | memoryview) -> None:
    """Validate a binary kernel v30 SELinux policy to exact EOF and check required N3 symbols."""
    _raw, parsed = _parse_v30(data)
    _resolve_required_rules(parsed)


def _resolve_required_rules(parsed: _ParsedPolicy) -> list[tuple[int, int, int, int]]:
    resolved: list[tuple[int, int, int, int]] = []
    for src_name, tgt_name, cls_name, perm_names in REQUIRED_SU_ALLOW_RULES:
        st = parsed.types.get(src_name)
        tt = parsed.types.get(tgt_name)
        cls_entry = parsed.classes.get(cls_name)
        if st is None or tt is None or cls_entry is None:
            raise PolicyFormatError(
                f"policy is missing required symbol ({src_name!r}, {tgt_name!r}, {cls_name!r})"
            )
        tc, perm_map = cls_entry
        mask = 0
        for pname in perm_names:
            pval = perm_map.get(pname)
            if pval is None or not (1 <= pval <= 32):
                raise PolicyFormatError(f"class {cls_name!r} is missing permission {pname!r}")
            mask |= 1 << (pval - 1)
        resolved.append((st, tt, tc, mask))
    return resolved


def extend_sepolicy(stock_bytes: bytes | bytearray | memoryview) -> bytes:
    """Return an extended v30 SELinux policy granting ``su`` ``setenforce`` and ``selinuxfs`` access.

    Validates ``stock_bytes`` from byte 0 to exact EOF before making any modification,
    updates existing ``AVTAB_ALLOWED`` entries in place or appends new 12-byte records
    to ``te_avtab`` without creating duplicate keys, and re-validates the resulting
    image to exact EOF before returning. Byte-for-byte idempotent.
    """
    raw, parsed = _parse_v30(stock_bytes)
    rules = _resolve_required_rules(parsed)

    buf = bytearray(raw[: parsed.av_end])
    appended = bytearray()
    new_nel = parsed.av_nel

    for st, tt, tc, mask in rules:
        existing = parsed.allowed_positions.get((st, tt, tc))
        if existing is not None:
            pos, datum = existing
            struct.pack_into("<I", buf, pos + 8, datum | mask)
        else:
            if new_nel >= 0xFFFFFFFF:
                raise PolicyFormatError("te_avtab entry count overflow")
            appended += struct.pack("<HHHHI", st, tt, tc, _AVTAB_ALLOWED, mask)
            new_nel += 1

    struct.pack_into("<I", buf, parsed.av_offset, new_nel)
    out = bytes(buf) + bytes(appended) + raw[parsed.av_end :]
    if len(out) > SEPOLICY_MAX_BYTES:
        raise PolicyFormatError(f"extended SELinux policy size {len(out)} exceeds {SEPOLICY_MAX_BYTES} bytes")
    validate_sepolicy(out)
    return out
