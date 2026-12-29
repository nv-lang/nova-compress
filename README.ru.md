[English](README.md) | **Русский**

# nova-compress

Кодеки сжатия для [Nova](https://nv-lang.org) — `deflate`/`gzip`/`zlib`
(чистый Nova, RFC 1950/1951/1952), одноразовое и потоковое
кодирование/декодирование с пределом-«бомбой» (D334) против бомб
декомпрессии, плюс контрольные суммы CRC-32/Adler-32, плюс brotli
(RFC 7932) **декодирование** через завендоренный C-декодер.

Бэкенд для brotli: декодер [google/brotli](https://github.com/google/brotli),
завендорен как ИСХОДНИК в `native/brotli/` (v1.2.1, только декодер —
`dec/` + `common/`, кодировщик отброшен) и собирается тонкой C-прослойкой
(`native/compress_shim.c`) — чистый C, для сборки этого пакета Rust/cargo не
нужен. brotlidec собирает себя сам из завендоренных исходников при первом
`nova test`/`nova build` через общий механизм сборки-с-кэшированием
`[ffi] vendor_src_dirs` (см. `native/brotli/VENDORED.md`) — ручная установка
через vcpkg/system не нужна, и предсобранный бинарник в репозиторий не
закоммичен (вручную положенная предсобранная библиотека под
`native/brotli/lib/` тоже работает как есть, минуя vendor-сборку). Всё
остальное (deflate, gzip, zlib, контрольные суммы) — чистый Nova, вообще без
нативных зависимостей.

Извлечено из монорепозитория Nova, из `std/encoding/compress`, в отдельный
репозиторий по
[плану 205](https://github.com/nv-lang/nova/blob/main/docs/plans/205-compress-out-of-nova-rt.md),
следуя паттерну нативных модулей, заложенному nova-tls для mbedTLS
([план 193](https://github.com/nv-lang/nova/blob/main/docs/plans/193-nova-tls-repo.md)):
фасад `.nv` + C-прослойка + завендоренный C-исходник, подключено через
`[ffi]`, без Rust. Публичный API не изменился по сравнению с
`std.encoding.compress` — сдвинулся только путь модуля
(`std.encoding.compress.*` -> `compress.*`).

## Переход на 0.4.0

В 0.4.1 тесты явно импортируют используемые эффекты из стандартной библиотеки. API пакета сохранён.

Обновите компилятор, стандартную библиотеку и runtime вместе до Oracle 0.1.20.
Compress 0.4.0 использует именованные аргументы атрибутов по D524
(`имя: значение`). Для Oracle 0.1.19 закрепите Compress 0.3.0.

Обновите требование версии Compress до 0.4 и пересоздайте lock-файл командой
`nova update`. В повторно используемой копии удалите старый архив из
`native/brotli/lib/`, чтобы Nova собрала декодер Brotli 1.2.1 из исходников.
Пересоберите и разверните worker новым тулчейном, затем обновите его SHA-256 в
конфигурации.

До выпуска Oracle CI использует компилятор, стандартную библиотеку и рантайм из коммита 5db229992. После выпуска повторите проверку по тегу oracle-v0.1.20.

## Использование

```nova
import compress.{gzip_decode, gzip_encode, brotli_decode}

fn round_trip() -> Result[(), CompressError] {
    ro raw = "hello, nova".bytes()
    ro packed = gzip_encode(raw, level: 6)!!
    ro back = gzip_decode(packed, max_output: 1 << 20)!!  // bomb-cap
    back
}
```

## OwnedDecode — декодирование недоверенного входа в изолированном воркере

`decode_owned` (one-shot) и инкрементальный сессионный API
(`decode_begin` → `feed` → `finish`) выполняют любой кодек в ОТДЕЛЬНОМ
процессе-воркере с обязательными лимитами, абсолютным дедлайном и токеном
отмены:

```nova
consume cancel = DecodeCancel.new()!!
consume s = decode_begin(worker, DecodeGzip,
                         DecodeLimits { encoded: 1 << 20, output: 1 << 22, memory: 2 << 30 },
                         DecodeDeadline.now().plus_millis(5000)!!, cancel)!!
s.feed(chunk)!!            // лимит encoded проверяется В ПОТОКЕ
ro data = s.finish()!!     // определённый исход; частичного успеха не бывает
```

Гарантии (покрыты сценариями D338, one-shot и сессия): обрезанный вход —
определённый отказ; лимиты output/encoded отказывают на cap+1 в потоке;
бомба — отказ по лимиту с убитым и подобранным воркером; отмена и дедлайн
соблюдаются перед каждой записью и в полёте (строго
`DecodeCancelled`/`DecodeTimedOut`); выход из scope без `finish` добирает
воркер (сирот нет); исполняемый файл воркера пинится SHA-256 и проверяется
перед каждым запуском (`DecodeIntegrity`).

Честность границ — байты против CPU: `encoded`/`output` — БАЙТОВЫЕ лимиты
протокола. `memory` — лимит процесса с платформенной семантикой: на Windows
job-object точно ограничивает COMMITTED-память; на Linux ставится
`RLIMIT_AS = memory + 4 ГиБ` VA-запаса (резервы nova_rt/libgc виртуальные и
сильно больше кучи), поэтому эффективный потолок кучи там мягче, а
переподписка даёт определённый отказ (malloc/OOM), никогда — тихое
усечение. CPU-время ограничивается дедлайном, а не отдельным rlimit:
guarded-воркер работает с компактной ареной фибер и `GC_NPROCS=1`, так что
CPU воркера ≈ wall-времени.

Бинарь воркера собирается отдельно (`nova build src/worker/main.nv
--mode release`), разворачивается по неизменяемому абсолютному пути и
передаётся в `DecodeWorker { executable, sha256, system_root }` — никакого
поиска в окружении.

## Структура

```
nova-compress/
├── nova.toml              [package] name = "compress"; [lib] src = "src"; [ffi] native shim
├── native/
│   ├── compress_shim.c      libbrotlidec backend (compiled via [ffi] c_shims)
│   ├── compress_shim.h       C-side prototypes (Nova <-> C ABI contract)
│   └── brotli/                vendored brotli v1.2.1 SOURCE (decoder-only)
│       ├── dec/                  upstream c/dec/*.{c,h}
│       ├── common/                upstream c/common/*.{c,h} (minus dictionary.bin*)
│       ├── include/brotli/         public decoder-facing headers
│       ├── LICENSE                 brotli's own MIT license
│       └── VENDORED.md             vendoring provenance + rebuild/bump notes
└── src/
    ├── ffi.nv                extern "C" fn declarations against native/compress_shim.c
    ├── error.nv                CompressError (typed error surface)
    ├── deflate.nv / inflate.nv  pure-Nova DEFLATE (RFC 1951) encode/decode
    ├── gzip.nv / zlib.nv        pure-Nova framing (RFC 1952 / RFC 1950) over deflate/inflate
    ├── checksum.nv              CRC-32 / Adler-32
    ├── brotli.nv                brotli (RFC 7932) decode over the C shim
    ├── *_test.nv                peer tests (same-module, positive)
    └── neg/                     EXPECT_COMPILE_ERROR fixtures (standalone CUs)
```

## Автономная сборка

Нужен тулчейн Nova (CLI `nova` + clang). Rust/cargo не нужен, ручная
установка brotli не нужна — brotlidec собирает себя сам из завендоренных
исходников в `native/brotli/` при первом запуске (положите предсобранную
библиотеку `brotlidec` под `native/brotli/lib/` вместо этого, если хотите
пропустить эту разовую сборку).

```sh
# Boehm GC (mandatory Nova runtime dep) needs its own lib/include dirs —
# point NOVA_GC_LIB_DIR (+ optional NOVA_GC_INCLUDE_DIR) at a prebuilt
# bdwgc if it isn't reachable via the default vcpkg/system lookup.
export NOVA_GC_LIB_DIR=/path/to/vcpkg_installed/x64-windows-static/lib
export NOVA_GC_INCLUDE_DIR=/path/to/vcpkg_installed/x64-windows-static/include

# `nova` does not (yet) bundle/locate the standard library relative to the
# nova.exe install — a standalone package must point it at a Nova checkout's
# std/ via NOVA_STD_PATH:
export NOVA_STD_PATH=/path/to/nova/std

# Ditto for the compiler's own C runtime (compiler-codegen/nova_rt/ + the
# libuv submodule it needs):
export NOVA_CG_INCLUDE=/path/to/nova/compiler-codegen
export NOVA_RT_DIR=/path/to/nova/compiler-codegen/nova_rt

nova test src
```

## Лицензия

Двойная лицензия — [MIT](LICENSE-MIT) или [Apache-2.0](LICENSE-APACHE), на
ваш выбор — те же условия, что у компилятора Nova и стандартной библиотеки.
Завендоренный исходник brotli под `native/brotli/` несёт собственную
апстримную MIT-лицензию (`native/brotli/LICENSE`).
