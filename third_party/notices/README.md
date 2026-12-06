# Third-party notices

Licence texts and attribution notices for shipping dependencies are collected here at packaging time
(generated from `third_party/manifest.lock`). Qt and libsecret are LGPL and are linked dynamically only; users
must remain able to replace them. GPL programs (Xvnc, x11vnc, xrdp) are test-only separate processes.

H.264 (optional, `scripts/freerdp-h264.sh`): the H.264-capable FreeRDP build is Apache-2.0 plus one RemoteWM patch
(`third_party/patches/freerdp-3.33.1/`, state of changes in its header). It only contains OpenH264's BSD-2 headers;
the decoder library is Cisco's prebuilt `libopenh264.so.8`, downloaded by the user, never redistributed by RemoteWM, and
carries the required attribution "OpenH264 Video Codec provided by Cisco Systems, Inc." Cisco's binary licence
(http://www.openh264.org/BINARY_LICENSE.txt) covers the AVC patent royalties only for that binary; a libopenh264
built from source has no patent licence and must not be shipped. No FFmpeg and no GPL code is involved.
