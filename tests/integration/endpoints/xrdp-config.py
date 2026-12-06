#!/usr/bin/env python3
"""Rewrite the distro xrdp.ini / sesman.ini for the rdp-xrdp test endpoint:
TLS-only security with our self-signed cert, a single Xvnc-backed session type
that is auto-selected (so client-supplied credentials log straight in), and no syslog."""
import re

def edit(path, globals_set, drop_sections=(), all_set=None):
    out, section, skip = [], None, False
    seen = set()
    for line in open(path).read().splitlines():
        m = re.match(r'\s*\[(.+)\]\s*$', line)
        if m:
            section = m.group(1)
            skip = section in drop_sections
        if skip:
            continue
        km = re.match(r'\s*[#;]?\s*([A-Za-z_]+)\s*=', line)
        if km and section == 'Globals' and km.group(1) in globals_set:
            if km.group(1) in seen:
                continue
            seen.add(km.group(1))
            line = '%s=%s' % (km.group(1), globals_set[km.group(1)])
        elif km and all_set and km.group(1) in all_set and not line.lstrip().startswith(('#', ';')):
            line = '%s=%s' % (km.group(1), all_set[km.group(1)])
        out.append(line)
    open(path, 'w').write('\n'.join(out) + '\n')

edit('/etc/xrdp/xrdp.ini',
     {'security_layer': 'tls', 'certificate': '/etc/xrdp/remotewm-cert.pem', 'key_file': '/etc/xrdp/remotewm-key.pem',
      'autorun': 'Xvnc', 'fork': 'true'},
     drop_sections=('Xorg', 'vnc-any', 'neutrinordp-any'),
     all_set={'EnableSyslog': 'false'})
edit('/etc/xrdp/sesman.ini', {}, all_set={'EnableSyslog': 'false'})
