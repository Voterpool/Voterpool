# Tasks

## 1. Порт Identity: страница связей агента

- [ ] 1.1 Ввести в `IIdentity` `MembershipStatusFilter`, `MembershipPage` и метод `orgsOfAgentPageAfter(agentId, afterOrgId, limit, filter)`; `listOrgsOfAgent` без изменений. Верификация: сборка; `seam_isolation` зелёный
- [ ] 1.2 Реализовать в `OrgRepository`/`LocalIdentity` слияние по `agent_orgs:{agent}:` за `org_id` на `BucketMergeScan`: чтение membership только для элементов страницы, пропуск записей без membership, фильтр статуса, `nextOrgId` последнего элемента. Код без пояснительных комментариев (AGENTS.md). Верификация: интеграционный тест на связях агента в организациях из `tests/fixtures/bucket_vectors.json` (бакеты 0/127/255) и середняке — страницы равны сортировке по org_id, возобновление строго после курсора, полная страница даёт непустой next, короткая — пустой
- [ ] 1.3 Обновить `FakeIdentity` в `tests/unit/test_scaling_ports.cpp` постраничным методом с тем же контрактом. Верификация: контрактный сценарий identity одинаково проходит на локальном и фейковом бэкендах, включая возобновление по курсору и фильтр по статусу

## 2. Инструмент get_agent

- [ ] 2.1 Добавить в схему `cursor` и `limit` с description; переписать обработчик: разбор limit, декод курсора (namespace `get_agent_organizations`), `orgsOfAgentPageAfter(Any)`, рендер `organizations` как `{items, next_cursor}`; -32602 с `data.field` на битый или чужой курсор. Верификация: `test_strict_args` (у каждого свойства схемы есть description) зелёный; интеграционные тесты — членства ACTIVE и PENDING в `organizations.items`, пустой список у агента без членств, ошибки курсора и лимита
- [ ] 2.2 Добавить интеграционный тест пагинации через границы бакетов: агент состоит в организациях из бакетов 0, 127, 255 и других, членств больше limit. Верификация: объединение страниц равно множеству всех членств, без дублей, в порядке org_id; `test_storage_repos.cpp` (прямой `listOrgsOfAgent`) остаётся зелёным без правок
- [ ] 2.3 Зафиксировать объём чтения: дельта тикеров (после разрушения итераторов) для страницы из конца списка связей против первой. Верификация: интеграционный тест на агенте с не менее 1000 связей по всем бакетам — итераторных операций не больше, чем у первой страницы, плюс константа
- [ ] 2.4 Перевести e2e-тесты, читавшие `organizations` как массив, на `organizations.items`. Верификация: e2e-набор зелёный

## 3. Регрессия и документация

- [ ] 3.1 Перегенерировать golden-fixture (`VOTERPOOL_GOLDEN=write`). Верификация: `git diff tests/fixtures/golden_scenario.json` затрагивает только шаг get_agent (массив → `{items, next_cursor}`); `GoldenRegression.CanonicalScenario` зелёный
- [ ] 3.2 Обновить docs/05 §1.12 (аргументы, конверт, порядок, limit), docs/14 — упоминания ответа get_agent, docs/16 §4 SH-3 (постраничный агрегат через Identity-порт; полный список — только SSE). Верификация: имена полей и аргументов в docs/05 совпадают со схемой инструмента (grep-чеклист)
- [ ] 3.3 Зафиксировать цену get_agent в `voterpool_hot_path_bench` до и после. Верификация: notes/bench-before.txt и notes/bench-after.txt в каталоге change'а

## 4. Интеграционная проверка

- [ ] 4.1 Полный прогон ctest (unit + integration + e2e + seam_isolation) зелёный. Верификация: ctest exit 0
