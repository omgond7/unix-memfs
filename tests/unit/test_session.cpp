#include <gtest/gtest.h>

#include <set>
#include <thread>
#include <vector>

#include "minifs/session.h"

using namespace minifs;

TEST(Sessions, CreateSession) {
    SessionManager m;
    Session& s = m.create_session();
    EXPECT_EQ(s.id(), 1u);
    EXPECT_EQ(s.cwd(), INODE_ROOT);
    EXPECT_LE(s.connected_at(), std::chrono::system_clock::now());
    EXPECT_EQ(m.get_session(s.id()), &s);
}

TEST(Sessions, DestroySession) {
    SessionManager m;
    uint64_t id = m.create_session().id();
    m.destroy_session(id);
    EXPECT_EQ(m.get_session(id), nullptr);
    m.destroy_session(id);  // destroying twice is harmless
    m.destroy_session(12345);
}

TEST(Sessions, MultipleSessionsIndependent) {
    SessionManager m;
    Session& a = m.create_session();
    Session& b = m.create_session();
    EXPECT_NE(a.id(), b.id());
    a.set_cwd(7);
    EXPECT_EQ(a.cwd(), 7u);
    EXPECT_EQ(b.cwd(), INODE_ROOT);
    m.destroy_session(a.id());
    EXPECT_EQ(m.get_session(b.id()), &b);  // b is unaffected and its reference stays valid
}

TEST(Sessions, SessionCountTracked) {
    SessionManager m;
    EXPECT_EQ(m.active_count(), 0u);
    uint64_t a = m.create_session().id();
    uint64_t b = m.create_session().id();
    EXPECT_EQ(m.active_count(), 2u);
    m.destroy_session(a);
    EXPECT_EQ(m.active_count(), 1u);
    m.destroy_session(b);
    EXPECT_EQ(m.active_count(), 0u);
}

TEST(Sessions, IdsAreNeverReused) {
    SessionManager m;
    uint64_t a = m.create_session().id();
    m.destroy_session(a);
    uint64_t b = m.create_session().id();
    EXPECT_GT(b, a);
}

TEST(Sessions, ConcurrentCreateAndDestroy) {
    SessionManager m;
    std::vector<std::thread> ts;
    std::vector<std::set<uint64_t>> ids(8);
    for (int t = 0; t < 8; ++t) {
        ts.emplace_back([&, t] {
            for (int i = 0; i < 200; ++i) {
                uint64_t id = m.create_session().id();
                ids[t].insert(id);
                m.destroy_session(id);
            }
        });
    }
    for (auto& t : ts) t.join();
    std::set<uint64_t> all;
    for (auto& s : ids) all.insert(s.begin(), s.end());
    EXPECT_EQ(all.size(), 8u * 200u);  // every id unique
    EXPECT_EQ(m.active_count(), 0u);
}
