# M-заметки из «production-rework» (compress + http), 2026-11-24

Локальная работа, без коммитов. Обе заметки — кандидаты в реестр M-заметок
компилятора/nova-compress при приёмке; до переноса в реестр живут здесь.

## 1. [M-test-runner-runtime-skip] `#test(skip_if(...))`

**Где болит:** `src/d338_owned_decode_test.nv` (compress) и
`nova-http-service-production/src/client/decompress_owned_test.nv` — lanes,
которым нужен отдельно собранный воркер (`COMPRESS_WORKER_EXE`).

**Суть:** в test-runner (compiler-codegen/src/test_runner.rs) пропуск существует
только на уровне компиляции (SKIP при CC-отсутствии/compile-error lane,
`Outcome::Skipped`) — **runtime-пропуска теста нет**. Тест, которому нужен
внешний артефакт (собранный воркер), без него падает RUN-FAIL вместо честного
SKIP — переносимый гейт (commit-able тест) невозможен.

**Предложение:** атрибут `#test(skip_if(<expr>))` — выражение вычисляется до
запуска; false-результат → строка `SKIP <path> # skip_if: <причина>`, lane
считается зелёной с явной пометкой (не тихий drop — см. принцип «not a silent
drop» в test_runner.rs). Выражение ограничить без-эффектным (например, env-чтение
через `#cfg`/compile-time env, чтобы не тащить эффекты в тест-раннер).

## 2. [M-compress-cancel-token-sharing] мост CancelToken → DecodeCancel

**Где болит:** nova-http `finalize_owned` (src/client/client.nv) — http-отмена
не прерывает запущенный owned-декод; декод держится до deadline'а воркера
(документировано в коде и REPORT-production-rework.md §6).

**Суть:** `DecodeCancel` (src/owned_decode.nv) — `consume value` с единственным
владельцем; нативный хендл (указатель `Cancel` с refcount в
native/decode_process.c) шарить между двумя fiber'ами нельзя: один владелец
передаёт токен в `decode_owned`, второй fiber физически не может вызвать
`cancel.cancel()` на тот же хендл — система типов это запрещает (и это честно:
consume = единственный владелец).

**СТАТУС (обновлено 2026-11-25): вариант (b) РЕАЛИЗОВАН — мост теперь возможен.**
В compress добавлены raw-ручки: `DecodeCancel @raw_handle()` (borrowed int-вид
нативного Cancel; контракт владения — в doc-комментарии: валиден только пока
жив токен) + `decode_cancel_request_raw(h)` / `decode_cancel_entered_raw(h)` /
`decode_cancel_shift_deadline_raw(h, ms)`. Детерминированные сценарии D338.5/5b
уже работают через fiber-мост на этих ручках.

Для http (п.2.3 приёмки) остаётся ОТДЕЛЬНАЯ доработка (не в этой приёмке):
мост «CancelToken → request_raw» — fiber, опрашивающий CancelToken и зовущий
`decode_cancel_request_raw`; требует прокидки raw-ручки воркера наружу
HttpClient-конфигурации и join'а fiber'а до cleanup токена.

До реализации http-моста ограничение честно задокументировано: http-отмена
не прерывает запущенный owned-декод, декод ограничен deadline'ом воркера
(watchdog убивает процесс, частичный успех невозможен).

## 3. [M-owned-decode-linux-rlimit-as] Linux: guard RLIMIT_AS несовместим с Boehm-GC-воркером

**Обнаружено:** 2026-11-25, попытка переноса гейта D338 на удалённый Linux-сервер
(Ubuntu 24.04, clang 18, пакет nova-oracle-0.1.6-linux-x86_64).

**Симптом:** под родительским guard'ом (`prlimit RLIMIT_AS = limits.memory`, 2 ГиБ)
воркер-процесс падает SIGABRT: `nova: fiber_arena mmap failed` — сначала 64 ГиБ
(дефолт резерва арены), с `NOVA_FIBER_STACK=512KB NOVA_FIBERS_PER_WORKER=64` —
всё равно (32 МБ): **libgc сам резервирует виртуальное адресное пространство
сверх лимита**. Без guard'а тот же воркер корректно отрабатывает NCD1→NCA1→NCE1→NCR1
(проверено вручную синтетическим запросом).

**Причина:** на Windows job-object лимитирует COMMITTED память (резерв VA не
считается) — работает; на Linux guard ставит RLIMIT_AS — это ВИРТУАЛЬНОЕ
пространство, с которым libgc/fiber-arena несовместимы при малых лимитах.

**Варианты решения (нужна постановка в compress/nova_rt):**
- a) Linux-guard через cgroups v2 `memory.max` (семантика committed, как job-object);
- b) RLIMIT_DATA вместо RLIMIT_AS (не ограничивает mmap-резервы);
- c) nova_rt: режим «компактной арены» для guarded-воркеров + Boehm без больших VA-резервов
  (NOVA_GC_LARGE_CONFIG=off / альтернативная сборка gc).

**РЕШЕНИЕ (реализовано локально в compress, 2026-11-25):** вариант (b)+компактная арена —
`native/decode_process.c`: на Linux `RLIMIT_AS = memory + 4 ГиБ` VA-headroom (измеренный
минимум для nova_rt+libgc; переподписка кучи сверх этого всё равно даёт определённый
отказ — fail-closed), worker-side `compress_worker_limits` симметрично;
`src/owned_decode.nv` `decode_command` задаёт guarded-воркеру компактную арену
`NOVA_FIBER_STACK=512KB`, `NOVA_FIBERS_PER_WORKER=64`, `GC_NPROCS=1` (однопоточный GC —
CPU-время воркера ≈ wall, RLIMIT_CPU не стреляет раньше дедлайна; только
`#cfg(target_os = "linux")`). Windows-путь не изменён.
**Проверено на selectel (Ubuntu 24.04, clang 18, 20 ядер):** compress-гейт PASS 8/0 ×2
(92/92, D338.5 PASS поимённо) и http-гейт PASS 7/0 ×2 (native socket-тесты включительно) —
логи в target/ обеих копий (gate-server-run{1,2}.log, gate-http-server-run{1,2}.log).

Дополнительно: детерминированность D338.5 больше не зависит от скорости машины — сценарий
переведён на fiber-мост через raw-ручки токена (`DecodeCancel @raw_handle()` +
`decode_cancel_request_raw`/`decode_cancel_entered_raw` в owned_decode.nv): fiber опрашивает
entered и запрашивает cancel строго ПОСЛЕ handshake → исход строго DecodeCancelled при
любой скорости декода (правка по решению владельца «иным способом», приёмка 2026-11-24).

## §4 Инкрементальный OwnedDecode (DecodeSession/NCD2, 2026-11-27)

Протокол запроса NCD1 → NCD2 (48 байт, без поля длины; конец ввода = EOF stdin;
воркер fail-closed exit 71 при превышении encoded_cap). Публичная поверхность:
`decode_begin` / `DecodeSession @feed` / `consume @finish` / `consume @cleanup`;
`decode_owned` — обёртка. Гейты 0.1.7: Windows PASS 8/0 (109/109 на CU,
target/gate-d338-win-017-incremental.log), selectel Linux ×2 PASS 8/0
(target/gate-017-linux-run{1,2}.log).

**Известная непокрытая ветка (принято приёмкой 2026-11-27, тестом не блокирует):**
отказы `decode_begin` ПОСЛЕ spawn (ошибки записи request / чтения NCA1-ack)
полагаются на auto-cleanup `Child` (kill без `mark_reaped`): воркер живым не
остаётся, но флаг `worker_reaped` в native record токена на этом пути не
выставляется и тестом ветка не покрыта.
