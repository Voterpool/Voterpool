# Сводка верификации change paginate-agent-orgs

Дата: 2026-12-11 · Машина: aarch64, 10 ядер · Базовая линия до правок: 319/319

## Полный набор (ctest)

Сборка | Каталог | Результат
Release, чистая (jemalloc ON) | /tmp/opencode/build-rel | **339/339 PASSED**
Release + AddressSanitizer/LeakSanitizer | build/ | затронутые наборы зелёные: 43 unit (MergeScanTest, CursorCodec, PageLimit, PageCursor, PageEnvelope, ScalingPortsContract, StrictArgs) + 53 integration (AgentOrgsPages, BucketMergeScan, SearchFeedPages, GoldenRegression, OnboardingFlow, StorageRepos, BucketScans, Discovery) + 6 e2e (E2eOnboarding, MultiAgent); отчётов ASan/LSan — 0

Добавлено тестов: 13 integration (`AgentOrgsPages.*`); unit: +4 `PageCursor.*`, +5 `MergeScanTest.*` (−1 `PrefixEnd`); integration примитива: +1 разреженный каталог, −2 `BoundedIterator.*`. Переведены на `organizations.items`: `test_onboarding_flow.cpp`, `test_onboarding_http.cpp`, `test_multi_agent_http.cpp`. `seam_isolation` — PASSED.

Примечание: весь e2e-набор, запущенный одним процессом (`--gtest_filter` без него), падает в двух тестах из-за общего глобального состояния метрик и SSE-хаба между тестами; те же тесты отдельными процессами (как запускает ctest) зелёные — свойство набора, к change не относится.

## Проверки спек

### agent-identity: Просмотр профиля агента (MODIFIED)
- Профиль с членствами: `ToolRendersActiveAndPendingMemberships` — 10 ACTIVE и 6 PENDING в `organizations.items` с полями org_id, name, role, status, voting_power.
- Пагинация через границы бакетов: `ToolPaginatesAcrossBucketBoundaries` — организации из бакетов 0/127/255, середняк и 12 прочих; обход limit=2 и limit=100 равен сортировке по org_id, без дублей; возобновление строго после курсора.
- Последняя страница / агент без членств: короткая страница и пустой список дают пустой `next_cursor`; полная страница ровно по limit даёт курсор на пустую страницу (`ExactlyFullPageCarriesCursorToEmptyPage`).
- Битый/чужой курсор и лимит: `LimitAndCursorErrorsAreRejected` (-32602 c `data.field`), собственная валидация обработчика без strict-gate: `HandlerValidatesLimitAndCursorWithoutStrictGate`.

### shard-seams: Агрегат организаций агента через Identity-порт (MODIFIED)
- Инструмент читает членства одним вызовом `IIdentity::orgsOfAgentPageAfter` (`AgentProfile.cpp`); `listOrgsOfAgent` остаётся у SSE-подписки и тестов (`test_storage_repos.cpp` зелёный без правок).
- Контракт порта одинаков на локальном бэкенде и фейке: `ScalingPortsContract.IdentityScenarioLocalAndFakeAgree` — страницы, возобновление, фильтры Any/ActiveOnly/PendingOnly.
- Порядок и полнота на уровне порта: `PortPagesFollowOrgIdOrderStrictlyAfterCursor`, `PortFiltersByMembershipStatusAcrossPages`, `PagedTraversalMatchesFullList`.

### list-pagination: Пустой курсор — начало списка (ADDED)
- `PageCursor.AbsentAndEmptyCursorMeanFirstPage`, `PageCursor.RejectsForeignMalformedAndNonStringCursors`; все обходы в `AgentOrgsPages.*` передают `cursor` в каждом запросе, включая пустой.

### Устойчивость
- Связь без membership между страницами пропускается и не занимает место в странице: `LinkWithoutMembershipBetweenPagesIsSkipped`.

## Стоимость (дельты тикеров RocksDB, после разрушения итераторов)

Страница через get_agent | Seek | Next
Агент с 1000 связями во всех 256 бакетах, первая (limit 50) | 256 | 50
Тот же агент, страница из конца списка | 256 | 51 (+1 пропуск записи курсора)
Агент с 3 членствами | 4 | 3

Разреженный агент: seek не больше числа занятых бакетов плюс один (`AgentOrgsPages.SparseAgentPageNeedsFewSeeks`, `BucketMergeScan.SparseCatalogPagesNeedOneSeekPerLanding`); плотный: не больше K на страницу (`DeepPageReadsNoMoreIteratorOpsThanFirstPagePlusConstant` на уровне порта и инструмента).

## Бенчмарк hot_path (Release, 500 итераций, медиана из 5 прогонов)

Операция | p50 до → после | p99 до → после
get_agent | 0.064 → 0.035 мс (−46 %) | 0.078 → 0.048 мс (−39 %)
search_first_page | 1.244 → 1.219 мс (−2 %) | 1.511 → 1.497 мс (−1 %)
search_deep_page | 1.215 → 1.123 мс (−8 %) | 1.490 → 1.362 мс (−9 %)

Промежуточная сборка с итератором на диапазон давала get_agent 0.155 мс (p99 0.182) — регрессия 2,4 раза; её прогоны сохранены как `bench-after-iter-per-range-run*.json`. Причина и решение — design.md, D6. Исходные прогоны: `bench-before-run*.json`, `bench-after-run*.json`; медианы: `bench-before.txt`, `bench-after.txt`.

## Находки при реализации

1. **Golden-fixture не покрывала get_agent.** В зафиксированной fixture шаг get_agent был ошибкой -32001: сценарий вызывал инструмент анонимно, и диспетчер отвергал вызов до обработчика. Вызов переведён под токен агента; в fixture шаг стал профилем с конвертом `organizations{items, next_cursor}` — единственное изменение файла.
2. **`const char*` в тесте.** Сравнение `def.name != "get_agent"` (`ToolDef::name` — `const char*`) сравнивало указатели: в Release проходило случайно из-за слияния одинаковых литералов компоновщиком, под ASan падало. Исправлено на сравнение строк — найдено ASan-прогоном.
