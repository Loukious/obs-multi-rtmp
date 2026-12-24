# micro-ecc (vendored)

Kenneth MacKay's micro-ecc 1.1 (`uECC.c`, its headers, `curve-specific.inc` and `platform-specific.inc`),
unmodified, BSD 2-clause licensed (see LICENSE.txt). The AVR and 32-bit ARM assembly files are left out: OBS
runs on x86-64 and arm64, where micro-ecc uses its portable C. Source:
https://github.com/kmackay/micro-ecc/archive/refs/tags/v1.1.tar.gz,
SHA-256 0e39fba553f6ae1870c3033201d3eaa61a59bf4aa3bdbabed7a26e1bb5b7e890.

TikTok's Android app keeps an ECDSA P-256 key per install for its ticket guard: it sends the public key
when it asks for a passport token and signs guarded requests with it. The plugin builds only P-256
(secp256r1) and gives micro-ecc the system's random numbers.
