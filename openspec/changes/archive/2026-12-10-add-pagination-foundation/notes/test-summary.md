# Сводка верификации change add-pagination-foundation

Дата: 2026-12-10 · Машина: aarch64, 10 ядер · Базовый набор до правок: 280/280

## Полный набор (ctest)

Сборка | Каталог | Результат
Release, чистая (jemalloc ON) | /tmp/opencode/build-rel | **307/307 PASSED**
Release + AddressSanitizer | build/ | **307/307 PASSED**, отчётов ASan/LSan — 0

Добавлено тестов: 23 unit + 4 integration. Golden-fixture не изменён (`git diff --stat tests/fixtures/golden_scenario.json` пуст). `seam_isolation` — PASSED.

## Проверки спеки list-pagination

- Конверт: полная страница → непустой next_cursor, короткая и пустая → пустой, ровно limit → непустой (`PageEnvelope.*`).
- Курсор: round-trip, произвольные байты keytail, URL-safe, чужой namespace / неизвестная версия / пусто / битая base64 / неканоничные хвостовые биты → -32602 с data.field (`CursorCodec.*`).
- Лимит: 1/100/default 50; 0/101/-1/строка/дробь/null/массив → -32602; тексты идентичны search_organizations; именованное поле (`votes_limit`) называется в тексте (`PageLimit.*`).
- Порядок и полнота по общему пулу: слияние трёх «бакетов» и трёх поддиапазонов одного бакета равно сортировке объединения; возобновление строго после курсора, включая отсутствующий курсор между элементами (`MergeScanTest.*`).
- Крайние бакеты: организации из bucket_vectors.json в бакетах 0/127/255 + середняк; страница limit=2 и следующая пересекают бакеты без дублей и пропусков; DISSOLVED-запись и чужое семейство ключей отсечены границей (`BucketMergeScan.FeedPagesAcrossBoundaryBucketsAreCompleteAndOrdered`).
- Ограниченный итератор: останавливается на границе без ручной проверки (за границей данные есть), пустой диапазон недействителен сразу после Seek (`BoundedIterator.*`).

## Модель стоимости (дельты тикеров RocksDB, каталог 4100 записей во всех 256 бакетах)

Страница | Seek | Next
Первая (limit 50) | 256 | 50
Из конца каталога (limit 50) | 256 | 51 (+1 пропуск записи курсора)

Не зависит от числа записей перед курсором (`BucketMergeScan.DeepPageReadsNoMoreThanFirstPagePlusConstant`).

## Бенчмарк hot_path (Release, 5000 итераций, медиана из 5 прогонов)

Операция | p50 до → после | p99 до → после
search_organizations | 85.8 → 88.4 мкс (+3.1%) | 110.0 → 114.6 мкс (+4.2%)
get_agent | 59.8 → 61.0 мкс (+2.1%) | 82.0 → 86.3 мкс (+5.2%)

Порог 10% соблюдён; диапазоны прогонов до и после перекрываются — база не меняет горячих путей. Исходные прогоны: notes/bench-before.txt, notes/bench-after.txt.
