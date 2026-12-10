# Design

## Context

Мотивация — proposal.md «Why». Текущее состояние:

- Связи хранятся в бакете ОРГАНИЗАЦИИ: `b{NNN}:agent_orgs:{agent}:{org}` → значение `ROLE/STATUS` (docs/16 §3.2, SH-3). Внутри бакета ключи отсортированы по org_id — готовый run для слияния.
- `OrgRepository::listOrgsOfAgent`: 256 seek по `agent_orgs:{agent}:`, `getMembership` на каждую связь, сортировка по org_id. Потребители: get_agent, whoami, SSE-подписка `/mcp/events` (`VoterpoolApp.cpp`), тесты.
- Значение `agent_orgs` несёт роль и статус, но не voting_power — полная карточка членства требует чтения membership в бакете той же организации (одно точечное чтение).
- AGENTS.md: пояснительный текст в файлах кода недопустим.

## Goals / Non-Goals

**Goals:**
- Страница стоит O(256 seek + limit·log K + limit точечных чтений) вместо чтения всех связей.
- Порядок org_id по возрастанию и состав полей элемента — как сейчас.
- Полный список для SSE-подписки сохранён.
- Фасет по статусу членства в сигнатуре порта — чтобы следующий change (whoami) не менял порт повторно.

**Non-Goals:**
- Пагинация whoami — change `paginate-whoami`.
- Изменение порядка или состава полей элемента.
- SSE-подписка — ей нужен полный список.

## Decisions

### D1. Сигнатура порта

```cpp
enum class MembershipStatusFilter { Any, ActiveOnly, PendingOnly };

struct MembershipPage {
    std::vector<Membership> items;
    std::string nextOrgId;      // непуст ⇔ items.size() == limit
};

virtual MembershipPage orgsOfAgentPageAfter(const std::string& agentId,
                                            const std::string& afterOrgId,
                                            std::int64_t limit,
                                            MembershipStatusFilter filter) = 0;
```

Курсор порта — сырое значение «org_id, после которого читать» (пустая строка — с начала): кодек и декод курсора остаются в инструменте, удалённая имплементация получает готовое значение и не знает про base64. `items` — полные `Membership`, как у `listOrgsOfAgent`, поэтому рендер элементов инструмента не меняется. Фильтр по статусу используется в этом change только со значением `Any`.

Альтернатива: порт принимает закодированный курсор — размывает ответственность (порт знает про транспортный формат) и мешает Remote-имплу на гейтвее.

### D2. Локальная имплементация: слияние + точечные чтения элементов страницы

`BucketMergeScan` по `agent_orgs:{agent}:` с курсорным хвостом `{org_id}`; для каждой записи — `getMembership(org, agent)`, запись без membership пропускается (рассинхрон индекса), фильтр по статусу, набор до limit. `nextOrgId` — org_id последнего элемента страницы. Итог: 256 seek + limit чтений вместо 256 seek + |все связи| чтений + сортировки.

### D3. `listOrgsOfAgent` остаётся

SSE-подписка и тесты нуждаются в полном списке; удаление сломало бы их. Разделение ролей (инструменты — постраничный метод, внутренние потребители — полный) фиксируют спецификации `shard-seams` и docs/16, а не комментарии в коде.

### D4. Конверт и аргументы

`organizations: {items, next_cursor}`; аргументы `cursor` и `limit` верхнего уровня (у инструмента один список), с description на английском в inputSchema (требование «Описания параметров во входных схемах»). Курсор — кодек базы: namespace `get_agent_organizations`, keytail `org_id`.

### D5. Golden-fixture

Шаг get_agent в fixture меняется (массив → объект). Fixture перегенерируется (`VOTERPOOL_GOLDEN=write`); ревью диффа: меняется только шаг get_agent.

## Risks / Trade-offs

- [Членство удалено между страницами] → связь `agent_orgs` удаляется той же транзакцией, что membership; запись без membership пропускается без ошибки.
- [256 seek на вызов] → пустые бакеты дёшевы; get_agent уже входит в hot_path_bench — числа до/после фиксируются.
- [Два похожих метода порта: страница и полный список] → путаница; снимается именованием и требованием shard-seams: инструменты — только постраничный метод.

## Migration Plan

Без миграции схемы. Контракт get_agent ломается: клиенты, читавшие `organizations` как массив, переходят на `organizations.items` и обход по `next_cursor`; docs/05 и docs/14 обновляются в том же release. Откат — rollback бинарника.

## Open Questions

Нет.
