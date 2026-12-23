# bade

`bade` adalah lapisan runtime native dan pengelola modul untuk Rupa. Library
ini menyediakan builtin global, modul stdlib native yang diimpor dengan
`import ... from rupa`, server HTTP, engine render template `.rpx`, utilitas
pendukung, serta arsip modul yang di-embed ke binary `rupa`.

Di workspace Rupa, `bade` dibangun sebagai library (`libbade.a` dan
`libbade.so`) dan binary manager (`bin/bade`). `core` bergantung pada `bade`
untuk menjalankan program Rupa, sedangkan `rupamod` menyediakan modul tingkat
atas yang dikemas ke arsip modul.

## Struktur

```text
bade/
├── include/bade.h          # header paket
├── manager/                # CLI bade + akses aset/arsip embedded
├── src/
│   ├── builtins.c          # builtin global (type, len, print, input, ...)
│   ├── stdlib.c            # registry modul native
│   ├── loader.c            # pemuat arsip modul ~/.rupa
│   ├── install.c           # implementasi perintah bade
│   ├── http_server.c       # HTTP server, dev/build server, aset runtime
│   ├── http_client.c       # HTTP client
│   ├── rpx.c               # renderer template .rpx native
│   ├── jsmin.c             # minifier JavaScript token-aware
│   ├── spec.c              # dukungan modul `spec`
│   ├── sqlite.c            # modul database SQLite
│   ├── crypto.c            # hash/base64/TLS helpers (OpenSSL)
│   ├── paint.c             # modul grafis lewat library multimedia
│   └── ...                 # os, io, strings, json, regex, datetime, dll.
└── LICENSE
```

## Modul native

Modul berikut didaftarkan di `src/stdlib.c` dan tersedia lewat
`import ... from rupa`:

`os`, `io`, `strings`, `html`, `json`, `thread`, `http`, `net`, `crypto`,
`datetime`, `regex`, `fsbase`, `spec`, `keyboard`, `collections`, `rpx`,
`process`, `perf`, `markdown`, `sqlite`, dan `paint`.

Builtin global seperti `type`, `len`, `isNull`, `toNumber`, `sort`, `input`,
`ctrl`, `print`/format string, `_events`, dan `_runtimeScript` didaftarkan
oleh `src/builtins.c`.

## Aset embedded dan arsip modul

Saat build workspace, satria dapat meng-embed dua jenis aset ke `bade`:

- **Arsip modul** (`modules`) — seluruh `rupamod/**/*.rp` dikemas ke
  `~/.rupa/rupa_modules.tar`. Loader mengekstraknya ke `~/.rupa/extracted`
  dan mendaftarkan modul `rupa.*`. Bila arsip di disk belum ada, arsip
  embedded dipakai sebagai bootstrap.
- **Web host template** (`webhost`) — `runtime/web/host.js.template` untuk
  bridge WASM web. Akses aset embedded memakai `getEmbed(key)` melalui
  `manager/embedded.c`.

## CLI `bade`

`bade` mengelola satu arsip modul di `~/.rupa/rupa_modules<ext>`:

```bash
bade list
bade add <name> <path> [version]
bade install <directory>
bade update <name> <path> [version]
bade remove <name>
bade help
```

Ekstensi arsip yang dikenali: `.tar.gz`, `.tgz`, `.tar`, `.tar.xz`, `.tar.bz2`.

## HTTP dan runtime browser

`src/http_server.c` menyediakan `http.createServer()`, static mount, server
development dengan auto-reload, serta crawl build statis. Runtime browser
`rupa.dom` didaftarkan lewat `_runtimeScript(body)`, diminify oleh
`src/jsmin.c`, lalu disajikan di `/__rupa/dom.js` dengan ETag dan URL
berversi hash.

`src/jsmin.c` adalah minifier JavaScript token-aware: komentar dan spasi
berlebih dibuang tanpa merusak string, regex, template literal, atau batas
ASI. Minifier ini juga dipakai oleh generator bridge web.

## Build

`bade` bukan proyek mandiri di repo Rupa. Build melalui workspace root:

```bash
satria -w --dev   # build development seluruh workspace
satria -w         # build + paket release workspace
```

Dependensi sistem mengikuti `WsBuildfile` di root: `libssl`/`libcrypto`,
`libsqlite3`, `pthread`, dan library multimedia untuk modul `paint`.

## Lisensi

Apache License 2.0 — lihat [`LICENSE`](./LICENSE).
