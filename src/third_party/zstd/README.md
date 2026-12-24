# zstd (vendored)

Meta's Zstandard 1.5.7 (`lib/common`, `lib/decompress`, `lib/compress`, the public headers), unmodified,
BSD licensed (see LICENSE; upstream is dual BSD/GPLv2). Source:
https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz,
SHA-256 eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3.

TikTok's LIVE room socket compresses messages with a zstd dictionary that the Android app downloads
through Gecko. The plugin links only the decoder; the encoder is used by the native tests' fixtures.
obs-deps' zstd is a static library built against the static C runtime, which the plugin cannot mix.
