# Brotli decoder (vendored)

Google's Brotli 1.1.0 decoder (`c/common`, `c/dec`, the decode headers), unmodified, MIT licensed
(see LICENSE). Source: https://github.com/google/brotli/archive/refs/tags/v1.1.0.tar.gz,
SHA-256 e720a6ca29428b803f4ad165371771f5398faba397edf6778837a18599ea13ff.

The bundled libcurl has no Brotli support. TikTok's Android app (TTNet) advertises
`Accept-Encoding: gzip, deflate, br`, so the plugin decodes `br` responses itself.
