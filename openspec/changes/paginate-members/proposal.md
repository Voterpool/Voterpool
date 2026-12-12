# Proposal

## Why

list_members возвращает голый массив всех ACTIVE-участников организации: при max_agents в сотни и тысячи агент получает непомерный ответ и не может запросить часть состава. Список живёт в одном бакете (одна организация — один бакет), поэтому пагинация здесь локальна и не требует ни слияния бакетов, ни миграции — только контракта и постраничного чтения по порядку хранения.

## What Changes

- **BREAKING**: list_members возвращает `{items, next_cursor}` вместо голого массива; добавлены аргументы `cursor` и `limit` ([1;100], по умолчанию 50).
- Порядок — agent_id по возрастанию (действующий порядок хранения); состав полей элемента (agent_id, role, voting_power, status) и правило доступа (только ACTIVE-участник организации) без изменений.
- Постраничное чтение — один ограниченный диапазон `b{NNN}:org:{org}:member:` в бакете организации; курсор — общий кодек базы (namespace `list_members`, ключ `agent_id`).
- Внутренние потребители полного списка членов (`countActiveMembers`, подсчёт админов в leave_organization, цикл по членам в cast_vote) не меняются.

## Capabilities

### New Capabilities

<!-- Нет: меняется требование существующей возможности. -->

### Modified Capabilities

- `organizations`: список участников — постраничный конверт в порядке agent_id.

## Impact

- Код: `include/storage/repositories/OrgRepository.h`, `src/storage/repositories/OrgRepository.cpp` (постраничный метод), `src/mcp/tools/CastVote.cpp` (обработчик list_members).
- Тесты: новые интеграционные тесты пагинации; читателей ответа list_members в существующих тестах нет — инструмент до change'а тестами не покрыт.
- Документация: docs/05 §1.8, docs/14.
- Зависит от: `add-pagination-foundation`.
