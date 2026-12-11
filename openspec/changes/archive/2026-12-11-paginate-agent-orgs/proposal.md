# Proposal

## Why

get_agent возвращает весь список организаций агента одним вложенным массивом: связи agent↔org разложены по бакетам организаций, и текущий обход делает 256 seek, точечное чтение membership на каждую связь и сортировку всего результата при каждом вызове, независимо от того, сколько элементов нужно клиенту. Мульти-организационный агент с сотнями членств получает непомерный ответ, а полная материализация на порту Identity не может быть слита на гейтвее кластера.

## What Changes

- **BREAKING**: `get_agent` возвращает `organizations` объектом `{items, next_cursor}` вместо массива; добавлены аргументы `cursor` и `limit` ([1;100], по умолчанию 50).
- Порт Identity: новый метод «страница связей агента после курсора» (org_id по возрастанию, фильтр по статусу членства); `listOrgsOfAgent` остаётся для внутренних потребителей полного списка (SSE-подписка `/mcp/events`).
- Локальная имплементация — на примитиве слияния бакетов (change `add-pagination-foundation`): 256 диапазонов `agent_orgs:{agent}:` за курсором, точечные чтения только для элементов страницы.
- Примитив слияния переработан: один общий итератор вместо итератора на диапазон (создание итератора на пустой диапазон стоило get_agent 2,4-кратной регрессии); неиспользуемые `BoundedIterator`/`prefixEnd` удалены.
- Курсор — общий кодек базы, кодирует `org_id`.
- Общее правило разбора аргумента курсора для всех постраничных списков: пустая строка и отсутствие аргумента — первая страница; значение неверного типа → -32602.
- Golden-fixture перегенерируется для шага get_agent — осознанное изменение контракта.

## Capabilities

### New Capabilities

<!-- Нет: меняются требования существующих возможностей. -->

### Modified Capabilities

- `agent-identity`: профиль агента с постраничным списком организаций (`organizations` как конверт, порядок org_id, полнота по всем бакетам).
- `shard-seams`: агрегат организаций агента читается инструментами через постраничный метод Identity-порта; полный список — только для внутренних потребителей.
- `list-pagination`: пустой курсор означает начало списка; курсор неверного типа отклоняется.

## Impact

- Код: `include/scaling/IIdentity.h`, `include/scaling/local_impls.h`, `src/scaling/local_impls.cpp`, `include/storage/repositories/OrgRepository.h`, `src/storage/repositories/OrgRepository.cpp`, `src/mcp/tools/AgentProfile.cpp`; фейк `FakeIdentity` в `tests/unit/test_scaling_ports.cpp`.
- Примитив слияния и общие хелперы: `include/storage/BucketMerge.h`, `src/storage/BucketMerge.cpp` (общий итератор, ленивые курсоры — design D6), `include/storage/RocksDBWrapper.h`, `src/storage/RocksDBWrapper.cpp` (удалён неиспользуемый `BoundedIterator`), `include/mcp/tools/Pagination.h`, `src/mcp/tools/Pagination.cpp` (`parsePageCursor`).
- Тесты: `tests/unit/test_scaling_ports.cpp`, `tests/unit/test_strict_args.cpp` (каталог), `tests/integration/test_golden_regression.cpp` (вызов get_agent под токеном агента, регенерация fixture), новые интеграционные тесты на крайних бакетах; `tests/e2e`, читающие `organizations` как массив.
- Документация: docs/05 §1.12, docs/14 (упоминания ответа get_agent), docs/16 §4 SH-3.
- Клиенты: читавшие `organizations` как массив переходят на `organizations.items` и обход по `next_cursor`.
- Зависит от: `add-pagination-foundation`.
