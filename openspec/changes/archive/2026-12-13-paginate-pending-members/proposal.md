# Proposal

## Why

list_pending_members возвращает голый массив всех заявок, а его документированный порядок — по времени подачи — сегодня получается сортировкой в памяти: индекс `pending:{org}:{agent}` упорядочен по агенту, время лежит в значении и не используется, каждая заявка дочитывается точечным чтением. Курсорная пагинация требует, чтобы порядок списка был порядком хранения, — индекс нужно переложить на ключ с временем.

## What Changes

- **BREAKING**: list_pending_members возвращает `{items, next_cursor}` вместо голого массива; добавлены аргументы `cursor` и `limit` ([1;100], по умолчанию 50).
- Порядок сохраняется документированный — requested_at по возрастанию, тай-брейк agent_id; элемент — `{agent_id, requested_at}`.
- Индекс заявок перекладывается на ключ с временем: `b{NNN}:pending:{org}:{ts19}:{agent}` (время = created_at членства, момент подачи); запись при подаче заявки и удаление при активации — теми же транзакциями, что и сейчас.
- Миграция схемы v4→v5 (docs/12): автоматически перекладывает существующие записи, время берётся из членства (источник истины); авто, идемпотентна, возобновляема, dry-run, фатальный отказ на битой записи.
- Конструктор ключа в Keys.h и запись в инвентаризационном манифесте.

## Capabilities

### New Capabilities

<!-- Нет: меняются требования существующих возможностей. -->

### Modified Capabilities

- `organizations`: видимость PENDING-заявок — постраничный список в порядке времени подачи.
- `data-persistence`: шаг миграции v4→v5 — индекс заявок, упорядоченный по времени.
- `bucket-keyspace`: формат ключа индекса PENDING-заявок под префиксом бакета организации.

## Impact

- Код: `include/storage/Keys.h`, `tests/fixtures/keyscope_manifest.txt`, `include/storage/repositories/IndexRepository.h`, `src/storage/repositories/IndexRepository.cpp` (add/remove/list заявок), `src/mcp/tools/JoinOrg.cpp` (запись индекса), `src/consensus/ConsensusEngine.cpp` (удаление при активации), `include/storage/SchemaVersion.h`, `src/storage/SchemaVersion.cpp` (v4→v5), `src/mcp/tools/ListPendingMembers.cpp`.
- Тесты: `tests/unit/test_keys_bucket.cpp`, `tests/integration/test_migration.cpp` (v4→v5), `tests/integration/test_onboarding_flow.cpp` (прямой `listPending` и чтение инструмента как массив), тесты, читавшие ответ list_pending_members как массив (`tests/unit/test_onboarding.cpp`; e2e `test_multi_agent_http.cpp`, `test_onboarding_http.cpp`).
- Документация: docs/01 §3.1, docs/05 §1.20, docs/12, docs/14.
- Откат после старта новых записей невозможен — восстановление из checkpoint (docs/12–13).
- Зависит от: `add-pagination-foundation`; номер шага миграции следует за шагом из `paginate-proposals`.
