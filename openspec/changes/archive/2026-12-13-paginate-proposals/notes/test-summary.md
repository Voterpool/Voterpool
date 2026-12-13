# Сводка верификации change paginate-proposals

Дата: 2026-12-13 · Машина: aarch64, 10 ядер · Сборка `build/`: Release + AddressSanitizer (Ninja, g++ 12.2, C++20)

## Полный набор (ctest)

`ctest --test-dir build -j 6` → **380/380 PASSED, exit 0** (65 c). Отчётов AddressSanitizer/LeakSanitizer — 0. `seam_isolation` — PASSED.

Добавлено тестов: +31 — unit +1 (`KeysV2.ProposalFeedKeysCarryOwnerBucketAndSortNewestFirst`), integration +8 (`ProposalFeedIndex.*`), +16 (`ProposalsPages.*`), +6 (`Migration.V3*`). Переведены на `items`: `tests/unit/test_onboarding.cpp`, `tests/integration/test_onboarding_flow.cpp`, `test_consent_flow.cpp`, `test_config_delta.cpp`; e2e `test_mcp_flow.cpp`, `test_onboarding_http.cpp`, `test_multi_agent_http.cpp`.

Примечание: e2e-набор, запущенный одним процессом (без `--gtest_filter`), падает в двух тестах — `E2eSse.DeadStreamsAreReleasedAndConnectionsGaugeFollowsLive` и `E2eMetrics.UnknownToolNamesAndMethodsDoNotCreateSeries` — из-за общего состояния между тестами; на чистой базе без правок этого change падает там же и на тех же строках. Теми тестами, что запускает ctest (отдельный процесс на тест), оба зелёные. К change не относится.

## Проверки спек

### consensus-engine: Просмотр предложений (MODIFIED)
- Хронологический порядок и тай-брейк: `ItemsGoNewestFirstWithPidTiebreak` — created_at по убыванию, предложения одной секунды упорядочены по proposal_id; состав полей элемента прежний.
- Полнота по каждому фильтру: `PaginationWithEachFilterIsCompleteAndDisjoint` — ACTIVE / COMPLETED / ALL при limit 1, 3, 7, 100; объединение страниц равно множеству, без дублей; число страниц = ⌈n/limit⌉ (+1 пустая, когда n кратно limit).
- Комбинация с `updated_since`: `PaginationWithUpdatedSince`; смена фильтра между страницами: `CursorResumesStrictlyAfterLastItemAcrossFilters`.
- Закрытие перемещает предложение между фильтрами: `ConsensusCloseBetweenPagesMovesProposalToCompleted`, `TimerCloseBetweenPagesMovesProposalToCompleted`, `DissolveBetweenPagesMovesProposalToCompleted`.
- Ошибки: `LimitAndCursorErrorsAreRejected` (-32602 c `data.field`), `HandlerValidatesLimitAndCursorWithoutStrictGate`, `AccessAndArgumentRulesAreUnchanged` (не-участник -32002, неизвестная орга -32004).

### data-persistence: Шаг миграции v3→v4 (ADDED)
- `V3PopulatedDatabaseIndexedOncePerProposal` — все четыре статуса в организациях из бакетов 0 и 255 → версия 4, ровно один ключ на предложение, записи предложений побайтно не изменены, метрика `{from="3",to="4"}` = 8.
- `V3ReopenIsNoOp`, `V3ResumeAfterFailedCommitMatchesReference`, `V3ResumeAfterFailedSecondBatchMatchesReference` (10 001 предложение: первый батч закоммичен, второй сорван → версия 3 и 10 000 ключей → докат равен эталону).
- `V3DryRunLeavesDatabaseUntouchedAndReportsCount`, `V3CorruptProposalIsFatalBeforeWrites` (init бросает, версия 3, база не тронута).

### bucket-keyspace: Индекс хронологии предложений (ADDED)
- `CreateProposalWritesSingleActiveKey`, `CreateProposalWritesKeyUnderOwnerBucket` (бакеты 0 и 255), инвентаризация — `KeysV2.InventoryManifestCoversEveryConstructor`.
- Перенос при закрытии: `EarlyConsensusMovesKeyToFinalStatus` (PASSED, REJECTED), `TimerCloseMovesKeyToFinalStatus` (REJECTED, EXPIRED), `DissolveMovesActiveKeysToExpired`, `DissolveSweepMovesStragglerKeyToExpired` (отставшее предложение, закоммиченное в окне между листингом и локом — через `beforeCommitHook`).
- Атомарность: `FailedCommitLeavesIndexUntouched`; пересборка: `RebuildOnStartRestoresKeysAndDropsStale` (без флага индекс не трогается, с флагом — восстановлен, устаревшие записи удалены).

## Стоимость (дельты тикеров RocksDB, после разрушения итераторов)

Страница get_proposals, limit 50 | Seek (граница в тесте) | Next (равенство в тесте)
Первая, архив 1000 ACTIVE | ≤ 3 (наблюдалось 1–2) | 50
После 499-го и 949-го элемента того же архива | ≤ (первая + 2) | ≤ 51 (+1 пропуск записи курсора)
filter=ACTIVE среди 750 завершённых | ≤ 3 (наблюдалось 1–2) | 50 — итератор не переступает ни одной чужой записи
filter=COMPLETED (три поддиапазона) | ≤ 6 | ≤ 53

`NUMBER_DB_NEXT` детерминирован (по числу вызовов), `NUMBER_DB_SEEK` — нет: RocksDB делает внутренний re-seek в зависимости от того, в memtable или SST лежат данные, поэтому Seek ограничен сверху, а не равенством.

## Находки при реализации

1. **`test_bucket_migration.cpp` зашиты версия и размер dry-run-отчёта.** Задача 3.4 ожидала «зелёный без правок», но подъём версии до 4 меняет `meta:schema_version` (строка 218: `"3"` → `VOTERPOOL_SCHEMA_VERSION`), а dry-run на v2-базе превьюит всю цепочку — отчёт 6 → 7 записей. Оба ожидания обновлены.
2. **Dry-run превьюит все шаги цепочки.** Существующий цикл `SchemaManager::run` после dry-run шага продолжает к следующему; для v3→v4 это точно (ключ строится из значения записи). Следствие для следующего change добавлено туда задачей: `paginate-pending-members` 1.3.
3. **Тикера точечных чтений нет.** В перечислении `Tickers` этой версии RocksDB нет `NUMBER_DB_GET`, поэтому «страница ACTIVE не читает чужих статусов» доказано счётчиком `Next` по индексу: страница ни разу не переступает запись другого статуса.
4. **Пересборка на старте — полная.** Простое повторное добавление не чинило бы потерянный перенос статуса (запись осталась бы под старым подстатусом), поэтому `rebuildFeedIndex` удаляет все записи `proposal_feed` во всех бакетах и строит заново; для этого добавлен третий конструктор ключа `Keys::proposalFeedPrefixIn` (задача 1.1 называла два).
5. **Плейбук.** В `Playbook.cpp` добавлена одна фраза о постраничности get_proposals (в задаче 4.1 — только docs): без неё агент, читающий плейбук, получил бы первые 50 и не узнал бы про обход по курсору.
6. **Одноучастническая организация закрывает предложение первым голосом** (CONSENT — круг из одного, MAJORITY — 100 %). Для тестов «закрытие по таймеру/роспуску» нужен второй участник, иначе предложение уйдёт в PASSED до проверяемого события.
