#!/usr/bin/env python3
"""Offline Post-Quantum (NIST FIPS 205 SLH-DSA-SHA2-128s) signer and build-list
manager for Milla Mac OS 9 updates.

Zero external dependencies (Python 3 standard library only: hashlib, hmac,
base64, secrets, urllib.request).

Private key stays strictly OFFLINE on your PC (default: ~/.milla-signing/milla_pq.key).
NEVER commit the private key to Git or upload it to GitHub Actions.

Commands:
  keygen [--key PATH]
      Generate a fresh SLH-DSA-SHA2-128s keypair (64-byte SK, 32-byte PK)
      and print the C array + hex public key to embed in src/browser/pq_sign.c.
  init [--key PATH] [--out signed-updates.txt]
      Fetch current safe builds from https://os94ever.arph.org/updates.txt,
      download & SHA-256 hash each .app.bin over HTTPS, and write a signed list.
  approve VERSION [--url URL] [--sha GITSHA] [--date YYYY-MM-DD] [--notes TEXT]
      Download & SHA-256 hash Milla-VERSION.app.bin over HTTPS, add/update it
      in signed-updates.txt, bump seq, and re-sign offline.
  blacklist VERSION --reason TEXT
      Remove VERSION from allow list, add a signed deny|VERSION|REASON entry,
      bump seq, and re-sign offline.
  verify [signed-updates.txt] [--pubkey HEX]
      Verify envelope framing (key-start + key-end) and SLH-DSA-SHA2-128s signature.
  selftest
      Run FIPS 205 sign/verify self-test and print timing.
"""
import argparse
import base64
import datetime
import hashlib
import hmac
import os
import secrets
import sys
import time
import urllib.request

# ---- NIST FIPS 205 SLH-DSA-SHA2-128s Parameters ----
N = 16
H = 63
D = 7
HP = H // D          # 9  (512 leaves per XMSS tree)
A = 12               # 4096 leaves per FORS tree
K = 14               # 14 FORS trees
W = 16               # lg_w = 4
LEN1 = 32
LEN2 = 3
LEN = LEN1 + LEN2    # 35
M_BYTES = 30
SIG_BYTES = N + K * (1 + A) * N + D * (LEN + HP) * N  # 7856
CTX = b"MILLA-UPDATES-V1"

TYPE_WOTS_HASH = 0
TYPE_WOTS_PK = 1
TYPE_TREE = 2
TYPE_FORS_TREE = 3
TYPE_FORS_ROOTS = 4
TYPE_WOTS_PRF = 5
TYPE_FORS_PRF = 6

BEGIN_LIST = "-----BEGIN MILLA PQ-SIGNED BUILD LIST V1-----"
BEGIN_SIG = "-----BEGIN MILLA PQ SIGNATURE-----"
END_SIG = "-----END MILLA PQ SIGNATURE-----"


def _make_adrs(layer: int, tree: int, atype: int, kp: int = 0, w6: int = 0, w7: int = 0) -> bytes:
    """22-byte compressed ADRS^c (FIPS 205 section 11.2.1)."""
    return (
        bytes([layer & 0xFF])
        + tree.to_bytes(8, "big")
        + bytes([atype & 0xFF])
        + kp.to_bytes(4, "big")
        + w6.to_bytes(4, "big")
        + w7.to_bytes(4, "big")
    )


class _Sha2Ctx:
    """Pre-seeded SHA-256 state for PK.seed || 0^48 (64 bytes)."""
    __slots__ = ("pk_seed", "_base")

    def __init__(self, pk_seed: bytes):
        self.pk_seed = pk_seed
        h = hashlib.sha256()
        h.update(pk_seed + b"\x00" * (64 - N))
        self._base = h

    def th(self, adrs_c: bytes, msg: bytes) -> bytes:
        h = self._base.copy()
        h.update(adrs_c)
        h.update(msg)
        return h.digest()[:N]


def _h_msg(r: bytes, pk_seed: bytes, pk_root: bytes, msg: bytes) -> bytes:
    m_prime = bytes([0, len(CTX)]) + CTX + msg
    d = hashlib.sha256(r + pk_seed + pk_root + m_prime).digest()
    # MGF1-SHA-256 with m=30 <= 32 needs only counter 0
    return hashlib.sha256(r + pk_seed + d + b"\x00\x00\x00\x00").digest()[:M_BYTES]


def _prf_msg(sk_prf: bytes, opt_rand: bytes, msg: bytes) -> bytes:
    m_prime = bytes([0, len(CTX)]) + CTX + msg
    return hmac.new(sk_prf, opt_rand + m_prime, hashlib.sha256).digest()[:N]


def _wots_msg_nibbles(msg16: bytes) -> list:
    out = []
    csum = 0
    for b in msg16:
        hi = b >> 4
        lo = b & 0xF
        out.append(hi)
        out.append(lo)
        csum += (15 - hi) + (15 - lo)
    out.append((csum >> 8) & 0xF)
    out.append((csum >> 4) & 0xF)
    out.append(csum & 0xF)
    return out


def _chain(ctx: _Sha2Ctx, x: bytes, start: int, steps: int, layer: int, tree: int, kp: int, chain_idx: int) -> bytes:
    tmp = x
    for s in range(start, start + steps):
        tmp = ctx.th(_make_adrs(layer, tree, TYPE_WOTS_HASH, kp, chain_idx, s), tmp)
    return tmp


def _wots_pk_gen(ctx: _Sha2Ctx, sk_seed: bytes, layer: int, tree: int, kp: int) -> bytes:
    parts = bytearray()
    for i in range(LEN):
        sk = ctx.th(_make_adrs(layer, tree, TYPE_WOTS_PRF, kp, i, 0), sk_seed)
        parts.extend(_chain(ctx, sk, 0, W - 1, layer, tree, kp, i))
    return ctx.th(_make_adrs(layer, tree, TYPE_WOTS_PK, kp, 0, 0), bytes(parts))


def _wots_sign(ctx: _Sha2Ctx, msg16: bytes, sk_seed: bytes, layer: int, tree: int, kp: int) -> bytes:
    nibs = _wots_msg_nibbles(msg16)
    sig = bytearray()
    for i, c in enumerate(nibs):
        sk = ctx.th(_make_adrs(layer, tree, TYPE_WOTS_PRF, kp, i, 0), sk_seed)
        sig.extend(_chain(ctx, sk, 0, c, layer, tree, kp, i))
    return bytes(sig)


def _wots_pk_from_sig(ctx: _Sha2Ctx, sig: bytes, msg16: bytes, layer: int, tree: int, kp: int) -> bytes:
    nibs = _wots_msg_nibbles(msg16)
    parts = bytearray()
    for i, c in enumerate(nibs):
        chunk = sig[i * N : (i + 1) * N]
        parts.extend(_chain(ctx, chunk, c, (W - 1) - c, layer, tree, kp, i))
    return ctx.th(_make_adrs(layer, tree, TYPE_WOTS_PK, kp, 0, 0), bytes(parts))


def _xmss_node(ctx: _Sha2Ctx, sk_seed: bytes, i: int, z: int, layer: int, tree: int) -> bytes:
    if z == 0:
        return _wots_pk_gen(ctx, sk_seed, layer, tree, i)
    lnode = _xmss_node(ctx, sk_seed, 2 * i, z - 1, layer, tree)
    rnode = _xmss_node(ctx, sk_seed, 2 * i + 1, z - 1, layer, tree)
    return ctx.th(_make_adrs(layer, tree, TYPE_TREE, 0, z, i), lnode + rnode)


def _xmss_tree_and_sign(ctx: _Sha2Ctx, msg16: bytes, sk_seed: bytes, idx: int, layer: int, tree: int):
    """Build all 2^HP leaves once, return (sig_xmss, root)."""
    sig_wots = _wots_sign(ctx, msg16, sk_seed, layer, tree, idx)
    nodes = [_wots_pk_gen(ctx, sk_seed, layer, tree, i) for i in range(1 << HP)]
    auth = bytearray()
    cur_idx = idx
    for h in range(HP):
        auth.extend(nodes[cur_idx ^ 1])
        nxt = []
        for j in range(0, len(nodes), 2):
            nxt.append(ctx.th(_make_adrs(layer, tree, TYPE_TREE, 0, h + 1, j >> 1), nodes[j] + nodes[j + 1]))
        nodes = nxt
        cur_idx >>= 1
    return sig_wots + bytes(auth), nodes[0]


def _xmss_pk_from_sig(ctx: _Sha2Ctx, idx: int, sig_xmss: bytes, msg16: bytes, layer: int, tree: int) -> bytes:
    sig_wots = sig_xmss[: LEN * N]
    auth = sig_xmss[LEN * N :]
    node = _wots_pk_from_sig(ctx, sig_wots, msg16, layer, tree, idx)
    for k in range(HP):
        ak = auth[k * N : (k + 1) * N]
        tidx = idx >> (k + 1)
        if ((idx >> k) & 1) == 0:
            node = ctx.th(_make_adrs(layer, tree, TYPE_TREE, 0, k + 1, tidx), node + ak)
        else:
            node = ctx.th(_make_adrs(layer, tree, TYPE_TREE, 0, k + 1, tidx), ak + node)
    return node


def _fors_indices(md: bytes) -> list:
    """Extract K=14 12-bit big-endian indices from 21-byte md."""
    out = []
    bit_pos = 0
    for _ in range(K):
        val = 0
        for _ in range(A):
            byte = md[bit_pos >> 3]
            bit = (byte >> (7 - (bit_pos & 7))) & 1
            val = (val << 1) | bit
            bit_pos += 1
        out.append(val)
    return out


def _fors_sign_and_pk(ctx: _Sha2Ctx, md: bytes, sk_seed: bytes, tree: int, kp: int):
    indices = _fors_indices(md)
    sig_fors = bytearray()
    roots = bytearray()
    t_leaves = 1 << A
    for i, idx in enumerate(indices):
        base = i * t_leaves
        # Secret value for chosen leaf
        sk_val = ctx.th(_make_adrs(0, tree, TYPE_FORS_PRF, kp, 0, base + idx), sk_seed)
        sig_fors.extend(sk_val)
        # Build FORS tree i iteratively
        nodes = [
            ctx.th(
                _make_adrs(0, tree, TYPE_FORS_TREE, kp, 0, base + j),
                ctx.th(_make_adrs(0, tree, TYPE_FORS_PRF, kp, 0, base + j), sk_seed),
            )
            for j in range(t_leaves)
        ]
        cur = idx
        for h in range(A):
            sig_fors.extend(nodes[cur ^ 1])
            nxt = []
            off = base >> (h + 1)
            for j in range(0, len(nodes), 2):
                nxt.append(ctx.th(_make_adrs(0, tree, TYPE_FORS_TREE, kp, h + 1, off + (j >> 1)), nodes[j] + nodes[j + 1]))
            nodes = nxt
            cur >>= 1
        roots.extend(nodes[0])
    fors_pk = ctx.th(_make_adrs(0, tree, TYPE_FORS_ROOTS, kp, 0, 0), bytes(roots))
    return bytes(sig_fors), fors_pk


def _fors_pk_from_sig(ctx: _Sha2Ctx, sig_fors: bytes, md: bytes, tree: int, kp: int) -> bytes:
    indices = _fors_indices(md)
    roots = bytearray()
    stride = (1 + A) * N
    t_leaves = 1 << A
    for i, idx in enumerate(indices):
        chunk = sig_fors[i * stride : (i + 1) * stride]
        sk_val = chunk[:N]
        auth = chunk[N:]
        tidx = i * t_leaves + idx
        node = ctx.th(_make_adrs(0, tree, TYPE_FORS_TREE, kp, 0, tidx), sk_val)
        for j in range(A):
            aj = auth[j * N : (j + 1) * N]
            tidx >>= 1
            if ((idx >> j) & 1) == 0:
                node = ctx.th(_make_adrs(0, tree, TYPE_FORS_TREE, kp, j + 1, tidx), node + aj)
            else:
                node = ctx.th(_make_adrs(0, tree, TYPE_FORS_TREE, kp, j + 1, tidx), aj + node)
        roots.extend(node)
    return ctx.th(_make_adrs(0, tree, TYPE_FORS_ROOTS, kp, 0, 0), bytes(roots))


def slh_keygen(seed: bytes = None):
    """Generate SLH-DSA-SHA2-128s keypair -> (sk64, pk32)."""
    if seed is None:
        seed = secrets.token_bytes(3 * N)
    assert len(seed) == 3 * N
    sk_seed, sk_prf, pk_seed = seed[:N], seed[N : 2 * N], seed[2 * N :]
    ctx = _Sha2Ctx(pk_seed)
    pk_root = _xmss_node(ctx, sk_seed, 0, HP, D - 1, 0)
    pk = pk_seed + pk_root
    sk = sk_seed + sk_prf + pk
    return sk, pk


def slh_sign(msg: bytes, sk: bytes, randomized: bool = True) -> bytes:
    assert len(sk) == 4 * N
    sk_seed, sk_prf, pk_seed, pk_root = sk[:N], sk[N : 2 * N], sk[2 * N : 3 * N], sk[3 * N :]
    ctx = _Sha2Ctx(pk_seed)
    opt_rand = secrets.token_bytes(N) if randomized else pk_seed
    r = _prf_msg(sk_prf, opt_rand, msg)
    digest = _h_msg(r, pk_seed, pk_root, msg)
    md = digest[:21]
    idx_tree = int.from_bytes(digest[21:28], "big") & ((1 << (H - HP)) - 1)
    idx_leaf = int.from_bytes(digest[28:30], "big") & ((1 << HP) - 1)

    sig_fors, cur_root = _fors_sign_and_pk(ctx, md, sk_seed, idx_tree, idx_leaf)
    sig_ht = bytearray()
    for layer in range(D):
        s_xmss, cur_root = _xmss_tree_and_sign(ctx, cur_root, sk_seed, idx_leaf, layer, idx_tree)
        sig_ht.extend(s_xmss)
        idx_leaf = idx_tree & ((1 << HP) - 1)
        idx_tree >>= HP
    assert cur_root == pk_root, "internal root mismatch"
    sig = r + sig_fors + bytes(sig_ht)
    assert len(sig) == SIG_BYTES
    return sig


def slh_verify(msg: bytes, sig: bytes, pk: bytes) -> bool:
    if len(pk) != 2 * N or len(sig) != SIG_BYTES:
        return False
    pk_seed, pk_root = pk[:N], pk[N:]
    ctx = _Sha2Ctx(pk_seed)
    r = sig[:N]
    fors_len = K * (1 + A) * N
    sig_fors = sig[N : N + fors_len]
    sig_ht = sig[N + fors_len :]

    digest = _h_msg(r, pk_seed, pk_root, msg)
    md = digest[:21]
    idx_tree = int.from_bytes(digest[21:28], "big") & ((1 << (H - HP)) - 1)
    idx_leaf = int.from_bytes(digest[28:30], "big") & ((1 << HP) - 1)

    node = _fors_pk_from_sig(ctx, sig_fors, md, idx_tree, idx_leaf)
    xmss_len = (LEN + HP) * N
    for layer in range(D):
        s_xmss = sig_ht[layer * xmss_len : (layer + 1) * xmss_len]
        node = _xmss_pk_from_sig(ctx, idx_leaf, s_xmss, node, layer, idx_tree)
        idx_leaf = idx_tree & ((1 << HP) - 1)
        idx_tree >>= HP
    return hmac.compare_digest(node, pk_root)


# ---- Signed Build List Management ----

def default_key_path() -> str:
    return os.path.join(os.path.expanduser("~"), ".milla-signing", "milla_pq.key")


def load_sk(path: str):
    raw = open(path, "r", encoding="utf-8").read().strip()
    sk = bytes.fromhex(raw)
    if len(sk) != 64:
        raise ValueError(f"Invalid key length {len(sk)} (expected 64 bytes)")
    return sk, sk[32:]


def build_signed_document(seq: int, date_str: str, allows: list, denies: list, sk: bytes) -> str:
    pk_hex = sk[32:].hex()
    lines = [
        BEGIN_LIST,
        "alg|SLH-DSA-SHA2-128s",
        f"key-start|{pk_hex}",
        f"seq|{seq}",
        f"date|{date_str}",
    ]
    for a in allows:
        notes = (a.get("notes") or "").replace("|", "/").replace("\r", "").replace("\n", "\\n")
        lines.append(
            f"allow|{a['version']}|{a['sha']}|{a['date']}|{a['size']}|{a['sha256']}|{a['url']}|{notes}"
        )
    for d in denies:
        reason = (d.get("reason") or "Revoked build").replace("|", "/").replace("\r", "").replace("\n", " ")
        lines.append(f"deny|{d['version']}|{reason}")
    lines.append(f"key-end|{pk_hex}")
    body = "\n".join(lines) + "\n"

    sig = slh_sign(body.encode("utf-8"), sk, randomized=True)
    b64 = base64.b64encode(sig).decode("ascii")
    wrapped = "\n".join(b64[i : i + 76] for i in range(0, len(b64), 76))
    return f"{body}{BEGIN_SIG}\n{wrapped}\n{END_SIG}\n"


def parse_and_verify_document(text: str, expected_pk_hex: str = None):
    text = text.replace("\r\n", "\n")
    if not text.startswith(BEGIN_LIST + "\n"):
        return False, "Missing start header", None
    sig_idx = text.find("\n" + BEGIN_SIG + "\n")
    if sig_idx < 0:
        return False, "Missing signature block", None
    body = text[: sig_idx + 1]
    rest = text[sig_idx + 1 + len(BEGIN_SIG) + 1 :]
    end_idx = rest.find("\n" + END_SIG)
    if end_idx < 0:
        return False, "Missing signature footer", None
    trailing = rest[end_idx + 1 + len(END_SIG) :].strip()
    if trailing:
        return False, "Unexpected trailing data after signature footer", None

    b64 = "".join(rest[:end_idx].split())
    try:
        sig = base64.b64decode(b64, validate=True)
    except Exception:
        return False, "Invalid base64 signature", None

    key_start = None
    key_end = None
    seq = 0
    date_str = ""
    allows = []
    denies = []
    for ln in body.splitlines():
        if ln.startswith("key-start|"):
            key_start = ln.split("|", 1)[1].strip().lower()
        elif ln.startswith("key-end|"):
            key_end = ln.split("|", 1)[1].strip().lower()
        elif ln.startswith("seq|"):
            seq = int(ln.split("|", 1)[1].strip())
        elif ln.startswith("date|"):
            date_str = ln.split("|", 1)[1].strip()
        elif ln.startswith("allow|"):
            p = ln.split("|", 7)
            if len(p) == 8:
                allows.append({
                    "version": p[1], "sha": p[2], "date": p[3],
                    "size": int(p[4]), "sha256": p[5].lower(), "url": p[6], "notes": p[7],
                })
        elif ln.startswith("deny|"):
            p = ln.split("|", 2)
            if len(p) >= 2:
                denies.append({"version": p[1], "reason": p[2] if len(p) > 2 else ""})

    if not key_start or not key_end or key_start != key_end:
        return False, "key-start and key-end missing or mismatched", None
    if expected_pk_hex and key_start != expected_pk_hex.lower():
        return False, "Public key does not match expected embedded key", None
    try:
        pk = bytes.fromhex(key_start)
    except ValueError:
        return False, "Invalid hex public key", None
    if not slh_verify(body.encode("utf-8"), sig, pk):
        return False, "SLH-DSA-SHA2-128s signature verification FAILED", None
    return True, "OK", {"pk": key_start, "seq": seq, "date": date_str, "allows": allows, "denies": denies}


def fetch_sha256(url: str):
    req = urllib.request.Request(url, headers={"User-Agent": "Milla-PQ-Signer/1.0"})
    h = hashlib.sha256()
    total = 0
    with urllib.request.urlopen(req, timeout=120) as resp:
        while True:
            chunk = resp.read(65536)
            if not chunk:
                break
            h.update(chunk)
            total += len(chunk)
    return total, h.hexdigest()


def cmd_keygen(args):
    path = args.key or default_key_path()
    if os.path.exists(path) and not args.force:
        print(f"Key already exists at {path} (pass --force to overwrite)", file=sys.stderr)
        return 1
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    t0 = time.time()
    sk, pk = slh_keygen()
    dt = time.time() - t0
    with open(path, "w", encoding="utf-8") as f:
        f.write(sk.hex() + "\n")
    try:
        os.chmod(path, 0o600)
    except Exception:
        pass
    print(f"Generated SLH-DSA-SHA2-128s keypair in {dt:.2f}s")
    print(f"Private key saved OFFLINE to: {path}")
    print(f"Public key (32 bytes hex):    {pk.hex()}")
    c_bytes = ", ".join(f"0x{b:02X}u" for b in pk)
    print(f"C array:\n    {c_bytes}")
    return 0


def cmd_init(args):
    sk, pk = load_sk(args.key or default_key_path())
    req = urllib.request.Request("https://os94ever.arph.org/updates.txt", headers={"User-Agent": "Milla-PQ-Signer/1.0"})
    raw = urllib.request.urlopen(req, timeout=30).read().decode("utf-8")
    allows = []
    for ln in raw.splitlines():
        if ln.startswith("#notes|") and allows:
            allows[-1]["notes"] = ln[7:]
            continue
        if not ln.strip() or ln.startswith("#"):
            continue
        p = ln.split("|")
        if len(p) >= 5:
            ver, sha, dt, sz, url = p[0], p[1], p[2], int(p[3]), p[4]
            if url.startswith("http://os94ever.arph.org/"):
                url = "https://" + url[len("http://"):]
            if args.max and len(allows) >= args.max:
                continue
            print(f"Hashing {ver} from {url} ...", flush=True)
            real_sz, digest = fetch_sha256(url)
            allows.append({
                "version": ver, "sha": sha, "date": dt,
                "size": real_sz, "sha256": digest, "url": url, "notes": "",
            })
    denies = [{"version": "0.11.38", "reason": "Reverted build"}]
    today = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%d")
    print("Signing with SLH-DSA-SHA2-128s ...", flush=True)
    t0 = time.time()
    doc = build_signed_document(1, today, allows, denies, sk)
    print(f"Signed in {time.time() - t0:.2f}s ({len(doc)} bytes)")
    with open(args.out, "w", encoding="utf-8", newline="\n") as f:
        f.write(doc)
    ok, msg, _ = parse_and_verify_document(doc, pk.hex())
    print(f"Self-verify {args.out}: {ok} ({msg})")
    return 0 if ok else 1


def cmd_approve(args):
    sk, pk = load_sk(args.key or default_key_path())
    seq, allows, denies = 0, [], []
    if os.path.exists(args.file):
        ok, msg, info = parse_and_verify_document(open(args.file, "r", encoding="utf-8").read(), pk.hex())
        if not ok:
            print(f"Existing {args.file} failed verification: {msg}", file=sys.stderr)
            return 1
        seq, allows, denies = info["seq"], info["allows"], info["denies"]

    url = args.url or f"https://github.com/Destiouj/milla-stream/releases/download/v{args.version}/Milla-{args.version}.app.bin"
    if not url.startswith("https://"):
        print("Error: updater download URL must be https://", file=sys.stderr)
        return 1
    if args.local:
        data = open(args.local, "rb").read()
        sz, digest = len(data), hashlib.sha256(data).hexdigest()
    else:
        print(f"Downloading & hashing {url} ...", flush=True)
        sz, digest = fetch_sha256(url)
    today = args.date or datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%d")
    entry = {
        "version": args.version, "sha": args.sha or "signed", "date": today,
        "size": sz, "sha256": digest, "url": url, "notes": args.notes or "",
    }
    allows = [entry] + [a for a in allows if a["version"] != args.version]
    denies = [d for d in denies if d["version"] != args.version]
    t0 = time.time()
    doc = build_signed_document(seq + 1, today, allows, denies, sk)
    with open(args.file, "w", encoding="utf-8", newline="\n") as f:
        f.write(doc)
    print(f"Approved {args.version} (sha256={digest[:16]}..., seq={seq + 1}) in {time.time() - t0:.2f}s -> {args.file}")
    return 0


def cmd_blacklist(args):
    sk, pk = load_sk(args.key or default_key_path())
    ok, msg, info = parse_and_verify_document(open(args.file, "r", encoding="utf-8").read(), pk.hex())
    if not ok:
        print(f"Existing {args.file} failed verification: {msg}", file=sys.stderr)
        return 1
    allows = [a for a in info["allows"] if a["version"] != args.version]
    denies = [d for d in info["denies"] if d["version"] != args.version]
    denies.insert(0, {"version": args.version, "reason": args.reason})
    today = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%d")
    t0 = time.time()
    doc = build_signed_document(info["seq"] + 1, today, allows, denies, sk)
    with open(args.file, "w", encoding="utf-8", newline="\n") as f:
        f.write(doc)
    print(f"Blacklisted {args.version} (seq={info['seq'] + 1}) in {time.time() - t0:.2f}s -> {args.file}")
    return 0


def cmd_verify(args):
    raw = open(args.file, "r", encoding="utf-8").read()
    t0 = time.time()
    ok, msg, info = parse_and_verify_document(raw, args.pubkey)
    dt = (time.time() - t0) * 1000.0
    if not ok:
        print(f"VERIFY FAILED: {msg}", file=sys.stderr)
        return 1
    print(f"VERIFY OK in {dt:.1f}ms | seq={info['seq']} date={info['date']} pk={info['pk']}")
    print(f"  Allowed builds ({len(info['allows'])}): {', '.join(a['version'] for a in info['allows'])}")
    print(f"  Blacklisted ({len(info['denies'])}): {', '.join(d['version'] for d in info['denies'])}")
    return 0


def cmd_selftest(args):
    t0 = time.time()
    sk, pk = slh_keygen(bytes(range(48)))
    t1 = time.time()
    msg = b"Milla PQ test message"
    sig = slh_sign(msg, sk, randomized=False)
    t2 = time.time()
    ok = slh_verify(msg, sig, pk)
    t3 = time.time()
    bad = slh_verify(msg + b"!", sig, pk)
    print(f"keygen={t1-t0:.2f}s sign={t2-t1:.2f}s verify={(t3-t2)*1000:.1f}ms sig={len(sig)}B ok={ok} tamper_rejected={not bad}")
    return 0 if (ok and not bad) else 1


def main():
    p = argparse.ArgumentParser(description="Milla Post-Quantum (SLH-DSA-SHA2-128s) Update Signer")
    sp = p.add_subparsers(dest="cmd", required=True)

    g = sp.add_parser("keygen")
    g.add_argument("--key", default=None)
    g.add_argument("--force", action="store_true")
    g.set_defaults(func=cmd_keygen)

    i = sp.add_parser("init")
    i.add_argument("--key", default=None)
    i.add_argument("--out", default="signed-updates.txt")
    i.add_argument("--max", type=int, default=8)
    i.set_defaults(func=cmd_init)

    a = sp.add_parser("approve")
    a.add_argument("version")
    a.add_argument("--key", default=None)
    a.add_argument("--file", default="signed-updates.txt")
    a.add_argument("--url", default=None)
    a.add_argument("--local", default=None)
    a.add_argument("--sha", default=None)
    a.add_argument("--date", default=None)
    a.add_argument("--notes", default="")
    a.set_defaults(func=cmd_approve)

    b = sp.add_parser("blacklist")
    b.add_argument("version")
    b.add_argument("--reason", required=True)
    b.add_argument("--key", default=None)
    b.add_argument("--file", default="signed-updates.txt")
    b.set_defaults(func=cmd_blacklist)

    v = sp.add_parser("verify")
    v.add_argument("file", nargs="?", default="signed-updates.txt")
    v.add_argument("--pubkey", default=None)
    v.set_defaults(func=cmd_verify)

    s = sp.add_parser("selftest")
    s.set_defaults(func=cmd_selftest)

    args = p.parse_args()
    sys.exit(args.func(args))


if __name__ == "__main__":
    main()
