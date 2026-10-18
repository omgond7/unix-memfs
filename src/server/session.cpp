#include "minifs/session.h"

namespace minifs {

Session& SessionManager::create_session() {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t id = next_id_++;
    auto session = std::make_unique<Session>(id);
    Session& ref = *session;
    sessions_.emplace(id, std::move(session));
    return ref;
}

void SessionManager::destroy_session(uint64_t session_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    sessions_.erase(session_id);
}

Session* SessionManager::get_session(uint64_t session_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sessions_.find(session_id);
    return it == sessions_.end() ? nullptr : it->second.get();
}

size_t SessionManager::active_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sessions_.size();
}

}  // namespace minifs
