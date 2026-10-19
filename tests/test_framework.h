#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace linas_test {

/** 轻量测试框架（与 uvnetplus/tests 同风格，零外部依赖）。 */
class TestRunner {
public:
    static TestRunner& Instance() {
        static TestRunner inst;
        return inst;
    }

    void AddTest(const std::string& name, std::function<void()> fn) {
        m_tests.push_back({name, fn});
    }

    int RunAll(const std::string& filter = "") {
        int passed = 0, failed = 0, total = 0;
        printf("\n========================================\n");
        printf("  Linas Unit Test Suite\n");
        printf("========================================\n\n");
        for(auto& t : m_tests) {
            if(!filter.empty() && t.name.find(filter) == std::string::npos)
                continue;
            total++;
            printf("[RUN ] %s\n", t.name.c_str());
            fflush(stdout);
            m_currentFailMsg.clear();
            m_currentFailed = false;
            try {
                t.fn();
            } catch(const std::exception& e) {
                m_currentFailed = true;
                m_currentFailMsg = e.what();
            } catch(...) {
                m_currentFailed = true;
                m_currentFailMsg = "unknown exception";
            }
            if(m_currentFailed) {
                printf("[FAIL] %s - %s\n", t.name.c_str(), m_currentFailMsg.c_str());
                failed++;
            } else {
                printf("[PASS] %s\n", t.name.c_str());
                passed++;
            }
            fflush(stdout);
        }
        printf("\n========================================\n");
        printf("  Results: %d passed, %d failed, %d total\n", passed, failed, total);
        printf("========================================\n\n");
        return failed > 0 ? 1 : 0;
    }

    void Fail(const std::string& msg) {
        m_currentFailed = true;
        m_currentFailMsg = msg;
    }

private:
    struct TestEntry {
        std::string name;
        std::function<void()> fn;
    };
    std::vector<TestEntry> m_tests;
    bool m_currentFailed = false;
    std::string m_currentFailMsg;
};

#define TEST_CASE(name) \
    static void test_##name(); \
    static bool test_reg_##name = (linas_test::TestRunner::Instance().AddTest(#name, test_##name), true); \
    static void test_##name()

#define CHECK(cond) do { \
    if(!(cond)) { \
        char _buf[256]; \
        snprintf(_buf, sizeof(_buf), "CHECK failed: %s (line %d)", #cond, __LINE__); \
        linas_test::TestRunner::Instance().Fail(_buf); \
        return; \
    } \
} while(0)

#define CHECK_EQ(a, b) do { \
    if((a) != (b)) { \
        char _buf[512]; \
        snprintf(_buf, sizeof(_buf), "CHECK_EQ failed: %s != %s (line %d)", #a, #b, __LINE__); \
        linas_test::TestRunner::Instance().Fail(_buf); \
        return; \
    } \
} while(0)

#define CHECK_NE(a, b) do { \
    if((a) == (b)) { \
        char _buf[512]; \
        snprintf(_buf, sizeof(_buf), "CHECK_NE failed: %s == %s (line %d)", #a, #b, __LINE__); \
        linas_test::TestRunner::Instance().Fail(_buf); \
        return; \
    } \
} while(0)

#define CHECK_CONTAINS(haystack, needle) do { \
    std::string _h(haystack), _n(needle); \
    if(_h.find(_n) == std::string::npos) { \
        char _buf[512]; \
        snprintf(_buf, sizeof(_buf), "CHECK_CONTAINS failed: '%s' not in '%.100s' (line %d)", \
                 _n.c_str(), _h.c_str(), __LINE__); \
        linas_test::TestRunner::Instance().Fail(_buf); \
        return; \
    } \
} while(0)

#define CHECK_NOT_CONTAINS(haystack, needle) do { \
    std::string _h(haystack), _n(needle); \
    if(_h.find(_n) != std::string::npos) { \
        char _buf[512]; \
        snprintf(_buf, sizeof(_buf), "CHECK_NOT_CONTAINS failed: '%s' in '%.100s' (line %d)", \
                 _n.c_str(), _h.c_str(), __LINE__); \
        linas_test::TestRunner::Instance().Fail(_buf); \
        return; \
    } \
} while(0)

/** 简易等待信号（异步断言用）。 */
class WaitSignal {
public:
    void Notify() {
        m_flag = true;
        m_cv.notify_all();
    }
    bool Wait(uint32_t ms = 10000) {
        std::unique_lock<std::mutex> lk(m_mtx);
        return m_cv.wait_for(lk, std::chrono::milliseconds(ms), [this] { return m_flag.load(); });
    }
    void Reset() { m_flag = false; }

private:
    std::mutex              m_mtx;
    std::condition_variable m_cv;
    std::atomic<bool>       m_flag{false};
};

} // namespace linas_test
