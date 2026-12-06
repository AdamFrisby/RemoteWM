#!/usr/bin/env python3
"""Host-side RDP reachability probe (stdlib only): sends an X.224 Connection
Request with an RDP Negotiation Request, reports the security protocol the
server selects and completes a TLS handshake.  Does not log in.

  rdp_probe.py HOST PORT [--expect tls|nla]
"""
import argparse, hashlib, socket, ssl, struct, sys

PROTO = {0: 'rdp', 1: 'tls', 2: 'nla', 8: 'nla-ex'}

def probe(host, port, requested):
    s = socket.create_connection((host, port), timeout=10)
    cookie = b'Cookie: mstshash=remotewm\r\n'
    neg = struct.pack('<BBHI', 1, 0, 8, requested)
    x224 = bytes([6 + len(cookie) + len(neg), 0xE0, 0, 0, 0, 0, 0]) + cookie + neg
    s.sendall(struct.pack('>BBH', 3, 0, 4 + len(x224)) + x224)
    hdr = s.recv(4)
    if len(hdr) < 4 or hdr[0] != 3:
        raise RuntimeError('no TPKT reply: %r' % hdr)
    body = b''
    while len(body) < struct.unpack('>H', hdr[2:4])[0] - 4:
        chunk = s.recv(4096)
        if not chunk:
            break
        body += chunk
    if len(body) < 7 or body[1] != 0xD0:
        raise RuntimeError('not an X.224 Connection Confirm: %r' % body)
    if len(body) < 15:
        return s, 'rdp', None
    typ, _flags, _len, val = struct.unpack('<BBHI', body[7:15])
    if typ == 3:
        return s, None, val  # negotiation failure code
    return s, PROTO.get(val, str(val)), None

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('host'); ap.add_argument('port', type=int)
    ap.add_argument('--expect', choices=['tls', 'nla'])
    a = ap.parse_args()
    try:
        results = {}
        for name, req in (('tls-only', 1), ('tls+nla', 3)):
            s, sel, failure = probe(a.host, a.port, req)
            results[name] = sel if sel else 'refused(code=%d)' % failure
            if sel in ('tls', 'nla', 'nla-ex') and 'tls_version' not in results:
                ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
                ctx.check_hostname = False; ctx.verify_mode = ssl.CERT_NONE
                t = ctx.wrap_socket(s)
                results['tls_version'] = t.version()
                results['cert_sha256'] = hashlib.sha256(t.getpeercert(binary_form=True)).hexdigest()
                t.close()
            else:
                s.close()
        best = results['tls+nla']
        ok = 'tls_version' in results and (not a.expect or best.startswith(a.expect))
        print('%s %s:%d offered(tls)->%s offered(tls+nla)->%s tls=%s cert_sha256=%s' % (
            'OK  ' if ok else 'FAIL', a.host, a.port, results['tls-only'], best,
            results.get('tls_version'), results.get('cert_sha256')))
        return 0 if ok else 1
    except Exception as e:  # noqa: BLE001 - diagnostic tool
        print('FAIL %s:%d %s' % (a.host, a.port, e))
        return 1

if __name__ == '__main__':
    sys.exit(main())
