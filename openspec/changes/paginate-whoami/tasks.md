# Tasks

## 1. Инструмент whoami

- [ ] 1.1 Добавить в схему whoami `memberships_cursor`, `memberships_limit`, `pending_cursor`, `pending_limit` с description; переписать обработчик на два вызова `orgsOfAgentPageAfter` (ActiveOnly, PendingOnly) с независимыми курсорами (namespace `whoami_memberships`, `whoami_pending`); ответ `memberships` и `pending` как `{items, next_cursor}`. Код без пояснительных комментариев (AGENTS.md). Верификация: `test_strict_args` зелёный; `tests/unit/test_whoami.cpp` переведён на новую форму и зелёный (профиль, членства, заявки, агент без членств)
- [ ] 1.2 Добавить в `tests/unit/test_whoami.cpp` сценарии независимой пагинации: второй страницы memberships при пустом pending_cursor, ошибки битого/чужого курсора для обоих аргументов, недопустимых лимитов. Верификация: тесты зелёные; курсор memberships не принимается в pending_cursor (-32602)

## 2. Межбакетная полнота

- [ ] 2.1 Добавить интеграционный тест: агент с ACTIVE-членствами и PENDING-заявками в организациях из `tests/fixtures/bucket_vectors.json` (бакеты 0/127/255) и других, обоих видов больше limit. Верификация: объединение страниц каждого списка равно полному множеству соответствующих связей (сверка с прямым `listOrgsOfAgent`), без дублей, в порядке org_id

## 3. Плейбук, e2e и документация

- [ ] 3.1 Обновить описание ответа whoami в `src/mcp/tools/Playbook.cpp` (memberships/pending — объекты с items и next_cursor; правило обхода по next_cursor для полного списка), не меняя JSON-шаблоны вызовов. Верификация: `tests/unit/test_playbook_json.cpp` зелёный без правок; текст плейбука упоминает `items` и `next_cursor` для whoami
- [ ] 3.2 Перевести e2e-сценарии, читавшие `memberships`/`pending` whoami как массивы, на `.items`. Верификация: e2e-набор зелёный
- [ ] 3.3 Обновить docs/05 §1.21 и docs/14-agent-playbook.md (аргументы, конверт, порядок, limit, правило обхода). Верификация: имена аргументов и полей в docs/05 совпадают со схемой инструмента (grep-чеклист)

## 4. Интеграционная проверка

- [ ] 4.1 Полный прогон ctest (unit + integration + e2e + seam_isolation) зелёный. Верификация: ctest exit 0
