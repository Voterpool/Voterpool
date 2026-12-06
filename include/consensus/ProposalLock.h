#pragma once

#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace voterpool {

// Контракт реестра (design D2):
//  1) forget(key) вызывается только после успешного коммита
//     терминального статуса предложения (включая путь роспуска:
//     EXPIRED-записи фиксируются тем же коммитом, что и статус
//     DISSOLVED организации).
//  2) Внутри критической секции из acquire() состояние предложения
//     и статус его организации перепроверяются из хранилища.
//
// После forget() повторный acquire() того же ключа создаёт новый
// экземпляр мьютекса, поэтому прежний держатель Guard и новый acquirer
// могут временно находиться в критических секциях разных объектов.
// Это безопасно благодаря (1)+(2): опоздавший избиратель прочтёт
// терминальный статус и получит -32003 Conflict, голос в распущенную
// организацию — -32004.
//
// Иерархия локов исключает тупики: операция держит не более одного
// proposal-лока и не более одного org-лока; если нужны оба — сначала
// proposal, затем organization; держатель org-лока никогда не ожидает
// proposal-локов. Отдельные экземпляры реестра (proposal/org) независимы.
class KeyedMutexRegistry {
public:
    class Guard {
    public:
        Guard() = default;
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
        Guard(Guard&& o) noexcept
            : reg_(std::exchange(o.reg_, nullptr)),
              key_(std::move(o.key_)),
              m_(std::move(o.m_)) {}
        Guard& operator=(Guard&& o) noexcept {
            if (this != &o) {
                release();
                reg_ = std::exchange(o.reg_, nullptr);
                key_ = std::move(o.key_);
                m_ = std::move(o.m_);
            }
            return *this;
        }
        ~Guard() { release(); }

    private:
        friend class KeyedMutexRegistry;
        Guard(KeyedMutexRegistry* reg, std::string key, std::shared_ptr<std::mutex> m)
            : reg_(reg), key_(std::move(key)), m_(std::move(m)) {
            if (!m_) return;
            try {
                m_->lock();
            } catch (...) {
                std::lock_guard lock(reg_->mapMutex_);
                reg_->retireLocked(key_, *m_);
                m_.reset();
                throw;
            }
        }

        void release() noexcept;

        KeyedMutexRegistry* reg_ = nullptr;
        std::string key_;
        std::shared_ptr<std::mutex> m_;
    };

    Guard acquire(const std::string& key) {
        std::shared_ptr<std::mutex> entry;
        {
            std::lock_guard lock(mapMutex_);
            auto& slot = locks_[key];
            if (!slot) slot = std::make_shared<std::mutex>();
            entry = slot;
        }
        return Guard(this, key, std::move(entry));
    }

    // Удаляет запись реестра. Живые Guard'ы удерживают мьютекс через
    // shared_ptr; физическое удаление откладывается до последнего unlock().
    void forget(const std::string& key) {
        std::lock_guard lock(mapMutex_);
        locks_.erase(key);
    }

    std::size_t size() const {
        std::lock_guard lock(mapMutex_);
        return locks_.size();
    }

private:
    void retireLocked(const std::string& key, const std::mutex& held) {
        auto it = locks_.find(key);
        if (it == locks_.end()) return;
        if (it->second.get() != &held) return;
        if (it->second.use_count() > 2) return;
        locks_.erase(it);
    }

    mutable std::mutex mapMutex_;
    std::map<std::string, std::shared_ptr<std::mutex>> locks_;
};

inline void KeyedMutexRegistry::Guard::release() noexcept {
    if (!m_) return;
    std::lock_guard lock(reg_->mapMutex_);
    reg_->retireLocked(key_, *m_);
    m_->unlock();
    m_.reset();
}

using ProposalLockRegistry = KeyedMutexRegistry;

}  // namespace voterpool
