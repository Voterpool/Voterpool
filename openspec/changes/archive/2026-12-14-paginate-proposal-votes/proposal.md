# Proposal

## Why

Карточка get_proposal для ACTIVE-участника включает все голоса предложения одним вложенным массивом: при сотнях и тысячах голосовавших карточка раздувается, а агенту, которому нужна сама карточка, приходится оплачивать весь список. Голоса лежат в одном бакете предложения (одна организация — один бакет), поэтому постраничное чтение локально и не требует ни слияния, ни миграции — только контракта вложенного списка.

## What Changes

- **BREAKING**: в ответе get_proposal поле `votes` становится объектом `{items, next_cursor}` вместо массива; добавлены опциональные аргументы `votes_cursor` и `votes_limit` ([1;100], по умолчанию 50).
- Порядок голосов — agent_id по возрастанию (действующий порядок хранения); состав элемента (agent_id, decision, power_at_vote) и правило доступа (только ACTIVE-участник организации) без изменений; остальные поля карточки не меняются.
- Постраничное чтение — один ограниченный диапазон `b{NNN}:org:{org}:proposal:{pid}:vote:` в бакете организации; курсор — общий кодек базы (namespace `get_proposal_votes`, ключ `agent_id`).
- `wait_proposal_close` (карточка без голосов) не меняется.

## Capabilities

### New Capabilities

<!-- Нет: меняется требование существующей возможности. -->

### Modified Capabilities

- `mcp-protocol`: инструмент get_proposal — постраничный вложенный список голосов.

## Impact

- Код: `include/storage/repositories/VoteRepository.h`, `src/storage/repositories/VoteRepository.cpp` (постраничный метод), `src/mcp/tools/GetProposal.cpp`.
- Тесты: новые интеграционные тесты пагинации голосов; тесты, читавшие `votes` как массив (`tests/unit/test_onboarding.cpp`; e2e `test_multi_agent_http.cpp`, `test_onboarding_http.cpp`).
- Документация: docs/05 §1.19, docs/14.
- Зависит от: `add-pagination-foundation`.
