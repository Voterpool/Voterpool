# Proposal

## Why

whoami — первый диагностический вызов агента, и сегодня он обязан вернуть весь список членств и заявок одним ответом: для мульти-организационного агента это сотни элементов при каждом подключении, а обход связей agent↔org размазан по 256 бакетам. Пагинация обоих списков с независимыми курсорами делает ответ whoami предсказуемо малым, сохраняя полный охват всех бакетов.

## What Changes

- **BREAKING**: `memberships` и `pending` в ответе whoami становятся объектами `{items, next_cursor}` вместо массивов.
- Новые опциональные аргументы `memberships_cursor` / `memberships_limit` и `pending_cursor` / `pending_limit` (limit [1;100], по умолчанию 50); вызов без аргументов возвращает первые страницы обоих списков.
- Оба списка читаются постраничным методом Identity-порта (изменение `paginate-agent-orgs`) с фильтрами ACTIVE и PENDING соответственно; порядок org_id по возрастанию, курсоры независимы.
- Текст плейбука (get_playbook) и docs/14 приводятся к новой форме ответа; JSON-шаблоны вызовов не меняются.

## Capabilities

### New Capabilities

<!-- Нет: меняется требование существующей возможности. -->

### Modified Capabilities

- `agent-identity`: инструмент whoami с постраничными списками членств и заявок.

## Impact

- Код: `src/mcp/tools/Whoami.cpp`, `src/mcp/tools/Playbook.cpp` (описание ответа whoami); используются `orgsOfAgentPageAfter` и кодек курсоров из предыдущих change'ов.
- Тесты: `tests/unit/test_whoami.cpp`, `tests/unit/test_playbook_json.cpp`, e2e-сценарии, читавшие `memberships`/`pending` как массивы; новые тесты независимой пагинации двух списков.
- Документация: docs/05 §1.21, docs/14-agent-playbook.md.
- Зависит от: `add-pagination-foundation`, `paginate-agent-orgs`.
