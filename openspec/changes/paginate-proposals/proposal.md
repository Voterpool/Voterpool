# Proposal

## Why

get_proposals возвращает все предложения организации одним голым массивом в порядке UUID, то есть фактически случайном: у зрелой организации тысячи предложений, агент получает непомерный ответ и не может запросить «самые новые N». Хронологичный порядок невозможен без вторичного индекса — ключ предложения `proposal:{pid}` не упорядочен по времени, а фильтр ACTIVE/COMPLETED при большом архиве заставляет читать каждое предложение.

## What Changes

- **BREAKING**: get_proposals возвращает `{items, next_cursor}` вместо голого массива; добавлены аргументы `cursor` и `limit` ([1;100], по умолчанию 50).
- Порядок — created_at по убыванию (новые первыми), тай-брейк proposal_id. Фильтры ACTIVE | COMPLETED | ALL и updated_since сохраняются и комбинируются с пагинацией.
- Новый вторичный индекс в бакете организации: `b{NNN}:proposal_feed:{org}:{status}:{rev19}:{pid}` — статус в ключе, чтобы фильтр по статусу seek'ал прямо в свой поддиапазон (COMPLETED — слияние поддиапазонов PASSED / REJECTED / EXPIRED).
- Миграция схемы v3→v4 (docs/12): автоматическая, идемпотентная, возобновляемая, с dry-run и фатальным отказом на битой записи до мутаций; строит индекс по всем существующим предложениям.
- Write-path: индекс пишется при создании предложения и переносится между статусами той же транзакцией, что смена статуса (консенсус, TTL, роспуск); пересобирается при `rebuild_index_on_start`.
- Инвентаризация keyspace: конструктор ключа в Keys.h и запись в `tests/fixtures/keyscope_manifest.txt`.

## Capabilities

### New Capabilities

<!-- Нет: меняются требования существующих возможностей. -->

### Modified Capabilities

- `consensus-engine`: просмотр предложений — постраничный список в хронологическом порядке с фильтрами.
- `data-persistence`: шаг миграции v3→v4 — индекс хронологии предложений.
- `bucket-keyspace`: индекс хронологии предложений под префиксом бакета организации.

## Impact

- Код: `include/storage/Keys.h`, `tests/fixtures/keyscope_manifest.txt`, `include/storage/repositories/ProposalRepository.h`, `src/storage/repositories/ProposalRepository.cpp`, `src/consensus/ConsensusEngine.cpp` (перенос при смене статуса), `src/mcp/tools/CreateProposal.cpp`, `include/storage/SchemaVersion.h`, `src/storage/SchemaVersion.cpp` (v3→v4), `src/server/AppContext.cpp` (rebuild), `src/mcp/tools/GetProposals.cpp`.
- Тесты: `tests/unit/test_keys_bucket.cpp`, `tests/integration/test_migration.cpp` (v3→v4 по образцу v2→v3 в `test_bucket_migration.cpp`), тесты, читавшие ответ get_proposals как массив (`tests/unit/test_onboarding.cpp`, `test_onboarding_flow.cpp`, `test_consent_flow.cpp`, `test_config_delta.cpp`; e2e `test_mcp_flow.cpp`, `test_onboarding_http.cpp`, `test_multi_agent_http.cpp`).
- Документация: docs/01 §2.4 и §3 (новый индекс), docs/05 §1.6, docs/12 §4.2, docs/14.
- Откат после старта новых записей невозможен (схема новее) — восстановление из checkpoint по docs/12–13.
- Зависит от: `add-pagination-foundation`.
