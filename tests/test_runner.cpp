/**
 * Linas 单元测试入口。
 *
 * 用法：
 *   ./linas_test_runner            # 跑全部用例
 *   ./linas_test_runner Share      # 只跑名字含 "Share" 的用例
 *   ctest --test-dir build/Linas --output-on-failure
 *
 * 约定：测试用例通过 TEST_CASE() 在各自 .cpp 中静态注册；
 * 临时文件一律放在 /tmp/linas_test_* 且用例结束前清理。
 */
#include "test_framework.h"

#include <cstring>

int main(int argc, char** argv) {
    std::string filter;
    for(int i = 1; i < argc; ++i) {
        if(std::strcmp(argv[i], "--filter") == 0 && i + 1 < argc)
            filter = argv[++i];
        else if(argv[i][0] != '-')
            filter = argv[i];
    }
    return linas_test::TestRunner::Instance().RunAll(filter);
}
