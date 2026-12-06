#!/usr/bin/env python3
"""Minimal RFB 3.8 client (stdlib only) used to verify the RemoteWM VNC test endpoints.

Performs the handshake (None, VncAuth, VeNCrypt X509*/TLS* sub-types), reads
ServerInit, fetches one or two full Raw framebuffer updates, optionally writes a
PNG screenshot and checks that the picture changes over time (liveness).

  vnc_check.py HOST PORT [--password PW] [--expect-security none|vncauth|vencrypt]
               [--expect-size WxH] [--png OUT.png] [--liveness SECONDS]
Exit status 0 on success.
"""
import argparse, hashlib, socket, ssl, struct, sys, time, zlib

# ---------------------------------------------------------------- tiny DES (encrypt only)
_IP = [58,50,42,34,26,18,10,2,60,52,44,36,28,20,12,4,62,54,46,38,30,22,14,6,64,56,48,40,32,24,16,8,
       57,49,41,33,25,17,9,1,59,51,43,35,27,19,11,3,61,53,45,37,29,21,13,5,63,55,47,39,31,23,15,7]
_FP = [40,8,48,16,56,24,64,32,39,7,47,15,55,23,63,31,38,6,46,14,54,22,62,30,37,5,45,13,53,21,61,29,
       36,4,44,12,52,20,60,28,35,3,43,11,51,19,59,27,34,2,42,10,50,18,58,26,33,1,41,9,49,17,57,25]
_E = [32,1,2,3,4,5,4,5,6,7,8,9,8,9,10,11,12,13,12,13,14,15,16,17,
      16,17,18,19,20,21,20,21,22,23,24,25,24,25,26,27,28,29,28,29,30,31,32,1]
_P = [16,7,20,21,29,12,28,17,1,15,23,26,5,18,31,10,2,8,24,14,32,27,3,9,19,13,30,6,22,11,4,25]
_PC1 = [57,49,41,33,25,17,9,1,58,50,42,34,26,18,10,2,59,51,43,35,27,19,11,3,60,52,44,36,
        63,55,47,39,31,23,15,7,62,54,46,38,30,22,14,6,61,53,45,37,29,21,13,5,28,20,12,4]
_PC2 = [14,17,11,24,1,5,3,28,15,6,21,10,23,19,12,4,26,8,16,7,27,20,13,2,
        41,52,31,37,47,55,30,40,51,45,33,48,44,49,39,56,34,53,46,42,50,36,29,32]
_SHIFTS = [1,1,2,2,2,2,2,2,1,2,2,2,2,2,2,1]
_S = [
 [14,4,13,1,2,15,11,8,3,10,6,12,5,9,0,7,0,15,7,4,14,2,13,1,10,6,12,11,9,5,3,8,
  4,1,14,8,13,6,2,11,15,12,9,7,3,10,5,0,15,12,8,2,4,9,1,7,5,11,3,14,10,0,6,13],
 [15,1,8,14,6,11,3,4,9,7,2,13,12,0,5,10,3,13,4,7,15,2,8,14,12,0,1,10,6,9,11,5,
  0,14,7,11,10,4,13,1,5,8,12,6,9,3,2,15,13,8,10,1,3,15,4,2,11,6,7,12,0,5,14,9],
 [10,0,9,14,6,3,15,5,1,13,12,7,11,4,2,8,13,7,0,9,3,4,6,10,2,8,5,14,12,11,15,1,
  13,6,4,9,8,15,3,0,11,1,2,12,5,10,14,7,1,10,13,0,6,9,8,7,4,15,14,3,11,5,2,12],
 [7,13,14,3,0,6,9,10,1,2,8,5,11,12,4,15,13,8,11,5,6,15,0,3,4,7,2,12,1,10,14,9,
  10,6,9,0,12,11,7,13,15,1,3,14,5,2,8,4,3,15,0,6,10,1,13,8,9,4,5,11,12,7,2,14],
 [2,12,4,1,7,10,11,6,8,5,3,15,13,0,14,9,14,11,2,12,4,7,13,1,5,0,15,10,3,9,8,6,
  4,2,1,11,10,13,7,8,15,9,12,5,6,3,0,14,11,8,12,7,1,14,2,13,6,15,0,9,10,4,5,3],
 [12,1,10,15,9,2,6,8,0,13,3,4,14,7,5,11,10,15,4,2,7,12,9,5,6,1,13,14,0,11,3,8,
  9,14,15,5,2,8,12,3,7,0,4,10,1,13,11,6,4,3,2,12,9,5,15,10,11,14,1,7,6,0,8,13],
 [4,11,2,14,15,0,8,13,3,12,9,7,5,10,6,1,13,0,11,7,4,9,1,10,14,3,5,12,2,15,8,6,
  1,4,11,13,12,3,7,14,10,15,6,8,0,5,9,2,6,11,13,8,1,4,10,7,9,5,0,15,14,2,3,12],
 [13,2,8,4,6,15,11,1,10,9,3,14,5,0,12,7,1,15,13,8,10,3,7,4,12,5,6,11,0,14,9,2,
  7,11,4,1,9,12,14,2,0,6,10,13,15,3,5,8,2,1,14,7,4,10,8,13,15,12,9,0,3,5,6,11]]

def _perm(v, table, nbits):
    r = 0
    for t in table:
        r = (r << 1) | ((v >> (nbits - t)) & 1)
    return r

def des_encrypt_block(key8: bytes, block8: bytes) -> bytes:
    k = _perm(int.from_bytes(key8, 'big'), _PC1, 64)
    c, d = k >> 28, k & 0xFFFFFFF
    subkeys = []
    for s in _SHIFTS:
        c = ((c << s) | (c >> (28 - s))) & 0xFFFFFFF
        d = ((d << s) | (d >> (28 - s))) & 0xFFFFFFF
        subkeys.append(_perm((c << 28) | d, _PC2, 56))
    v = _perm(int.from_bytes(block8, 'big'), _IP, 64)
    l, r = v >> 32, v & 0xFFFFFFFF
    for sk in subkeys:
        x = _perm(r, _E, 32) ^ sk
        f = 0
        for i in range(8):
            six = (x >> (42 - 6 * i)) & 0x3F
            row = ((six >> 4) & 2) | (six & 1)
            col = (six >> 1) & 0xF
            f = (f << 4) | _S[i][row * 16 + col]
        l, r = r, l ^ _perm(f, _P, 32)
    return _perm((r << 32) | l, _FP, 64).to_bytes(8, 'big')

assert des_encrypt_block(bytes.fromhex('133457799BBCDFF1'), bytes.fromhex('0123456789ABCDEF')).hex() == '85e813540f0ab405'

def vnc_auth_response(password: str, challenge: bytes) -> bytes:
    key = (password.encode('latin-1') + b'\0' * 8)[:8]
    key = bytes(int('{:08b}'.format(b)[::-1], 2) for b in key)  # VNC uses bit-reversed key bytes
    return des_encrypt_block(key, challenge[:8]) + des_encrypt_block(key, challenge[8:16])

# ---------------------------------------------------------------- RFB
SEC_NAMES = {1: 'None', 2: 'VncAuth', 16: 'Tight', 19: 'VeNCrypt', 5: 'RA2', 6: 'RA2ne', 129: 'RA2_256', 130: 'RA2ne_256'}
VENCRYPT = {256: 'Plain', 257: 'TLSNone', 258: 'TLSVnc', 259: 'TLSPlain', 260: 'X509None', 261: 'X509Vnc', 262: 'X509Plain'}

class Fail(Exception):
    pass

class Rfb:
    def __init__(self, host, port, timeout=15):
        self.s = socket.create_connection((host, port), timeout=timeout)
        self.info = {}

    def rd(self, n):
        buf = bytearray()
        while len(buf) < n:
            chunk = self.s.recv(min(1 << 20, n - len(buf)))
            if not chunk:
                raise Fail('connection closed by server (wanted %d more bytes)' % (n - len(buf)))
            buf += chunk
        return bytes(buf)

    def reason(self):
        (n,) = struct.unpack('>I', self.rd(4))
        return self.rd(min(n, 4096)).decode('utf-8', 'replace')

    def do_vncauth(self, password):
        if password is None:
            raise Fail('server requires a password')
        self.s.sendall(vnc_auth_response(password, self.rd(16)))

    def handshake(self, password, prefer_x509=True):
        ver = self.rd(12)
        if not ver.startswith(b'RFB 003.008'):
            raise Fail('unexpected server version %r' % ver)
        self.info['version'] = ver.decode().strip()
        self.s.sendall(b'RFB 003.008\n')
        (n,) = self.rd(1)
        if n == 0:
            raise Fail('server refused: ' + self.reason())
        types = list(self.rd(n))
        self.info['security_types'] = [SEC_NAMES.get(t, str(t)) for t in types]
        if 1 in types:
            sec = 1
        elif 2 in types:
            sec = 2
        elif 19 in types:
            sec = 19
        else:
            raise Fail('no supported security type in %r' % types)
        self.s.sendall(bytes([sec]))
        self.info['security'] = SEC_NAMES[sec]
        if sec == 2:
            self.do_vncauth(password)
        elif sec == 19:
            if self.rd(2) != b'\x00\x02':
                raise Fail('VeNCrypt version != 0.2')
            self.s.sendall(b'\x00\x02')
            if self.rd(1) != b'\x00':
                raise Fail('VeNCrypt version rejected')
            (cnt,) = self.rd(1)
            subs = list(struct.unpack('>%dI' % cnt, self.rd(4 * cnt)))
            self.info['vencrypt_subtypes'] = [VENCRYPT.get(t, str(t)) for t in subs]
            order = [261, 260, 258, 257] if prefer_x509 else [258, 257, 261, 260]
            sub = next((t for t in order if t in subs), None)
            if sub is None:
                raise Fail('no supported VeNCrypt subtype in %r' % subs)
            self.s.sendall(struct.pack('>I', sub))
            if self.rd(1) != b'\x01':
                raise Fail('VeNCrypt subtype rejected')
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
            ctx.check_hostname = False
            ctx.verify_mode = ssl.CERT_NONE
            if sub in (257, 258):  # anonymous DH
                ctx.maximum_version = ssl.TLSVersion.TLSv1_2
                ctx.set_ciphers('ADH:AECDH:@SECLEVEL=0')
            self.s = ctx.wrap_socket(self.s)
            self.info['security'] = 'VeNCrypt/' + VENCRYPT[sub]
            self.info['tls'] = '%s %s' % (self.s.version(), self.s.cipher()[0])
            der = self.s.getpeercert(binary_form=True)
            if der:
                self.info['cert_sha256'] = hashlib.sha256(der).hexdigest()
            if sub in (258, 261):
                self.do_vncauth(password)
        (res,) = struct.unpack('>I', self.rd(4))
        if res != 0:
            raise Fail('authentication failed: ' + self.reason())
        self.s.sendall(b'\x01')  # ClientInit: shared
        w, h = struct.unpack('>HH', self.rd(4))
        self.rd(16)
        (nl,) = struct.unpack('>I', self.rd(4))
        self.info.update(width=w, height=h, name=self.rd(nl).decode('utf-8', 'replace'))
        self.w, self.h = w, h
        # 32bpp little-endian, R at shift 16 (BGRX on the wire); Raw encoding only.
        self.s.sendall(struct.pack('>BxxxBBBBHHHBBBxxx', 0, 32, 24, 0, 1, 255, 255, 255, 16, 8, 0))
        self.s.sendall(struct.pack('>BxHi', 2, 1, 0))

    def grab(self):
        """Request a full non-incremental update, return RGB bytes (w*h*3)."""
        fb = bytearray(self.w * self.h * 4)
        self.s.sendall(struct.pack('>BBHHHH', 3, 0, 0, 0, self.w, self.h))
        covered = 0
        while covered < self.w * self.h:
            (t,) = self.rd(1)
            if t == 0:
                (nrects,) = struct.unpack('>xH', self.rd(3))
                for _ in range(nrects):
                    x, y, w, h, enc = struct.unpack('>HHHHi', self.rd(12))
                    if enc != 0:
                        raise Fail('unexpected encoding %d' % enc)
                    data = self.rd(w * h * 4)
                    for row in range(h):
                        o = ((y + row) * self.w + x) * 4
                        fb[o:o + w * 4] = data[row * w * 4:(row + 1) * w * 4]
                    covered += w * h
            elif t == 2:
                pass  # bell
            elif t == 3:
                (n,) = struct.unpack('>xxxI', self.rd(7))
                self.rd(n)
            elif t == 1:
                first, ncol = struct.unpack('>xHH', self.rd(5))
                self.rd(ncol * 6)
            else:
                raise Fail('unexpected server message type %d' % t)
        rgb = bytearray(self.w * self.h * 3)
        rgb[0::3], rgb[1::3], rgb[2::3] = fb[2::4], fb[1::4], fb[0::4]
        return bytes(rgb)

def write_png(path, w, h, rgb):
    def chunk(tag, data):
        return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag + data))
    raw = b''.join(b'\0' + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0))
                + chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b''))

def dominant(rgb):
    from collections import Counter
    px = [rgb[i:i + 3] for i in range(0, len(rgb), 3 * 97)]  # sparse sample
    col, n = Counter(px).most_common(1)[0]
    return '#%02x%02x%02x' % tuple(col), len(set(px))

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('host'); ap.add_argument('port', type=int)
    ap.add_argument('--password')
    ap.add_argument('--expect-security', choices=['none', 'vncauth', 'vencrypt'])
    ap.add_argument('--expect-size')
    ap.add_argument('--expect-colour', help='expected dominant (root) colour, #rrggbb')
    ap.add_argument('--prefer-anon-tls', action='store_true')
    ap.add_argument('--png')
    ap.add_argument('--liveness', type=float, default=0, help='re-grab after N seconds and require a change')
    a = ap.parse_args()
    try:
        c = Rfb(a.host, a.port)
        c.handshake(a.password, prefer_x509=not a.prefer_anon_tls)
        i = c.info
        want = {'none': 'None', 'vncauth': 'VncAuth', 'vencrypt': 'VeNCrypt'}.get(a.expect_security)
        if want and not i['security'].startswith(want):
            raise Fail('negotiated %s, expected %s' % (i['security'], want))
        if a.expect_size and a.expect_size != '%dx%d' % (i['width'], i['height']):
            raise Fail('size %dx%d, expected %s' % (i['width'], i['height'], a.expect_size))
        img = c.grab()
        col, distinct = dominant(img)
        i['dominant_colour'], i['distinct_sampled_colours'] = col, distinct
        if distinct < 3:
            raise Fail('framebuffer looks blank (%d distinct colours)' % distinct)
        if a.expect_colour and a.expect_colour.lower() != col:
            raise Fail('dominant colour %s, expected %s' % (col, a.expect_colour))
        if a.png:
            write_png(a.png, c.w, c.h, img)
            i['png'] = a.png
        if a.liveness:
            time.sleep(a.liveness)
            i['changed_after_%gs' % a.liveness] = c.grab() != img
            if not i['changed_after_%gs' % a.liveness]:
                raise Fail('framebuffer did not change in %gs' % a.liveness)
        print('OK   %s:%d %s' % (a.host, a.port, ' '.join('%s=%s' % (k, str(v).replace(' ', '_') if k != 'name' else repr(v)) for k, v in i.items())))
        return 0
    except (Fail, OSError, ssl.SSLError, struct.error) as e:
        print('FAIL %s:%d %s (%s)' % (a.host, a.port, e, getattr(locals().get('c'), 'info', {})))
        return 1

if __name__ == '__main__':
    sys.exit(main())
