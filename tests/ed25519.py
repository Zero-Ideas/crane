"""Ed25519 (RFC 8032), small and slow, for the tests only: the standard library has none."""
import hashlib

P = 2**255 - 19
Q = 2**252 + 27742317777372353535851937790883648493
D = -121665 * pow(121666, P - 2, P) % P
ROOT = pow(2, (P - 1) // 4, P)


def add(a, b):
    x, y, u, v = (a[1] - a[0]) * (b[1] - b[0]) % P, (a[1] + a[0]) * (b[1] + b[0]) % P, 2 * a[3] * b[3] * D % P, 2 * a[2] * b[2] % P
    e, f, g, h = y - x, v - u, v + u, y + x
    return e * f % P, g * h % P, f * g % P, e * h % P


def times(n, p):
    out = (0, 1, 1, 0)
    while n:
        if n & 1:
            out = add(out, p)
        p, n = add(p, p), n >> 1
    return out


def unpack(raw):
    y = int.from_bytes(raw, "little")
    sign, y = y >> 255, y & (2**255 - 1)
    x2 = (y * y - 1) * pow(D * y * y + 1, P - 2, P) % P
    x = pow(x2, (P + 3) // 8, P)
    if (x * x - x2) % P:
        x = x * ROOT % P
    if y >= P or (x * x - x2) % P:
        raise ValueError("not a point")
    x = P - x if x & 1 != sign else x
    return x, y, 1, x * y % P


def pack(p):
    z = pow(p[2], P - 2, P)
    x, y = p[0] * z % P, p[1] * z % P
    return (y | (x & 1) << 255).to_bytes(32, "little")


G = unpack((4 * pow(5, P - 2, P) % P).to_bytes(32, "little"))


def h(*parts):
    return int.from_bytes(hashlib.sha512(b"".join(parts)).digest(), "little")


def expand(seed):
    d = hashlib.sha512(seed).digest()
    return int.from_bytes(d[:32], "little") & (2**254 - 8) | 2**254, d[32:]


def public(seed):
    return pack(times(expand(seed)[0], G)).hex()


def sign(seed, message):
    a, prefix = expand(seed)
    pub, r = pack(times(a, G)), h(prefix, message) % Q
    big = pack(times(r, G))
    return (big + ((r + h(big, pub, message) * a) % Q).to_bytes(32, "little")).hex()


def verify(pub, message, sig):
    try:
        pub, sig = bytes.fromhex(pub), bytes.fromhex(sig)
        s = int.from_bytes(sig[32:], "little")
        a, r = unpack(pub), unpack(sig[:32])
        return len(sig) == 64 and s < Q and pack(times(s, G)) == pack(add(r, times(h(sig[:32], pub, message) % Q, a)))
    except ValueError:
        return False
