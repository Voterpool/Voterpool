# Сводка верификации change paginate-search-feed

Дата: 2026-12-10 · Машина: aarch64, 10 ядер

## Полный набор (ctest)

Сборка | Каталог | Результат
Release, чистая (jemalloc ON) | /tmp/opencode/build-rel | **319/319 PASSED** (52.9 s)
Debug + AddressSanitizer/LeakSanitizer | build/ | **59/59 PASSED** (затронутые наборы: SearchFeedPages, BucketScans, Discovery, ScalingPortsContract, GoldenRegression, база слияния и курсоров), отчётов ASan/LSan — 0

Добавлено тестов: 12 integration (`SearchFeedPages.*`). Переведены на постраничный API: `test_bucket_scans.cpp` (страницы limit=2 пересекают бакеты 0/127/255), `test_scaling_ports.cpp` (`FakeDirectory::feedPageAfter`, контрактный сценарий включает возобновление по курсору).

## Проверки спек

### discovery: Полнота пагинации при фильтрах по общему пулу бакетов
- Фильтр плюс курсор через границы бакетов: `TagFilterPaginatesAcrossBucketBoundaries` — тег в бакетах 0/127/255, середняке и прочих, страницы limit=2; объединение страниц равно множеству, без дублей, новые первыми.
- Категория и подстрока имени: `CategoryFilterPaginatesAcrossBucketBoundaries`, `NameQueryPaginatesAcrossBucketBoundaries`; тип и комбинация тип + теги: `TypeFilterPaginatesWithCursor`.
- Смена фильтра между страницами: `FilterChangeBetweenPagesAppliesNewFilterAfterCursor`.
- Роспуск между страницами: `DissolvedOrganizationBetweenPagesIsSkippedWithoutError`.
- Порядок порта на трёх бакетах: `PortPagesFollowGlobalOrderStrictlyAfterCursor` — полная страница даёт курсор, короткая — пустой, возобновление строго после курсора (включая отсутствующий курсор между записями).

### discovery: Объём чтения страницы не зависит от размера каталога
- Глубокая страница: `DeepPageReadsNoMoreIteratorOpsThanFirstPagePlusConstant` — 10 000 организаций, seek/next страницы из конца ленты не больше первой плюс K.
- Селективный фильтр: `SelectiveCandidatesReadNoFeedEntries` — 3 кандидата среди 10k: 0 seek/next на уровне порта, меньше 2K seek на уровне инструмента; широкий фильтр (1500 кандидатов > порога 1024) идёт лентой: `WideCandidateSetPaginatesThroughFeedPath`.
- Оба пути идентичны: `CandidateDirectPathMatchesFeedPathByteForByte`.

### discovery: Неизменность формата ответа и курсора search_organizations
- `GoldenRegression.CanonicalScenario` — побайтно, включая `next_cursor`.
- `MalformedCursorIsRejected` — без разделителя, нечисловая и переполняющая временная часть → -32602; валидный курсор за концом ленты → пустая страница.

## Стоимость (дельты тикеров RocksDB, каталог 10 000 организаций во всех 256 бакетах)

Страница через инструмент search_organizations, limit 50 | Seek | Next
Первая | 256 + 50 (`countActiveMembers` на элемент) | 50
Из конца ленты | 256 + 50 | 51 (+1 пропуск записи курсора)

## Бенчмарк hot_path (Release, 500 итераций, медиана из 5 прогонов)

Операция | p50 до → после | p99 до → после
search_first_page | 2.456 → 1.255 мс | 2.843 → 1.535 мс
search_deep_page | 84.154 → 1.227 мс | 93.365 → 1.523 мс
search_organizations (name-запрос) | 0.087 → 0.033 мс | 0.127 → 0.050 мс

Отношение p99 глубокой страницы к первой после изменения — 0.99 (порог 1.5). Исходные прогоны: `bench-before-run*.json`, `bench-after-run*.json`; медианы: `bench-before.txt`, `bench-after.txt`. Обоснование порога прямого пути: `candidate-direct-threshold.md`.
