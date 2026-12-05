/**
 * 核心逻辑单元测试：配置写回、SQL 方言、口令强度、指标分桶、审计保留期。
 * 全部为纯逻辑用例（不启动进程、不依赖外部服务）。
 */
#include "test_framework.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "auth_manager.h"
#include "config_writer.h"
#include "metrics_bucket.h"
#include "sql.h"

namespace fs = std::filesystem;
using namespace linas;

namespace {

std::string ReadAll(const std::string& path) {
    std::ifstream in(path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void WriteAll(const std::string& path, const std::string& content) {
    std::ofstream out(path, std::ios::trunc);
    out << content;
}

const std::string kCfgPath = "/tmp/linas_test_writer.conf";

} // namespace

/*==================== 配置写回（CConfigWriter::SetValues）====================*/

TEST_CASE(Core_ConfigWriter_ReplaceExisting) {
    WriteAll(kCfgPath,
             "[Web]\nport=8080\n; 注释保留\nauthRequired=true\n\n[Media]\nscanDir=./media\n");
    std::vector<CConfigWriter::SectionValues> values = {
        {"Web", {{"port", "9090"}}},
    };
    std::string error;
    CHECK(CConfigWriter::SetValues(kCfgPath, values, error));
    const std::string content = ReadAll(kCfgPath);
    CHECK_CONTAINS(content, "port=9090");
    CHECK_NOT_CONTAINS(content, "port=8080");
    CHECK_CONTAINS(content, "; 注释保留");          // 注释保留
    CHECK_CONTAINS(content, "authRequired=true");   // 同段其它键保留
    CHECK_CONTAINS(content, "[Media]");             // 其它段保留
    fs::remove(kCfgPath);
}

TEST_CASE(Core_ConfigWriter_AppendKeyIntoSection) {
    WriteAll(kCfgPath, "[Web]\nport=8080\n\n[Media]\nscanDir=./media\n");
    std::vector<CConfigWriter::SectionValues> values = {
        {"Web", {{"metricsToken", "secret"}}},
    };
    std::string error;
    CHECK(CConfigWriter::SetValues(kCfgPath, values, error));
    const std::string content = ReadAll(kCfgPath);
    const size_t web = content.find("[Web]");
    const size_t media = content.find("[Media]");
    const size_t token = content.find("metricsToken=secret");
    CHECK(web != std::string::npos && token != std::string::npos);
    CHECK(token < media);                            // 追加在 [Web] 段内，不越段
    fs::remove(kCfgPath);
}

TEST_CASE(Core_ConfigWriter_CreateSection) {
    WriteAll(kCfgPath, "[Web]\nport=8080\n");
    std::vector<CConfigWriter::SectionValues> values = {
        {"Storage", {{"smartInterval", "300"}, {"pollInterval", "30"}}},
    };
    std::string error;
    CHECK(CConfigWriter::SetValues(kCfgPath, values, error));
    const std::string content = ReadAll(kCfgPath);
    CHECK_CONTAINS(content, "[Storage]");
    CHECK_CONTAINS(content, "smartInterval=300");
    CHECK_CONTAINS(content, "pollInterval=30");
    fs::remove(kCfgPath);
}

TEST_CASE(Core_ConfigWriter_MultiSectionPreservesOrder) {
    WriteAll(kCfgPath, "[A]\nx=1\n\n[B]\ny=2\n\n[C]\nz=3\n");
    std::vector<CConfigWriter::SectionValues> values = {
        {"B", {{"y", "22"}}},
        {"A", {{"x", "11"}}},
    };
    std::string error;
    CHECK(CConfigWriter::SetValues(kCfgPath, values, error));
    const std::string content = ReadAll(kCfgPath);
    CHECK(content.find("[A]") < content.find("[B]"));
    CHECK(content.find("[B]") < content.find("[C]"));
    CHECK_CONTAINS(content, "x=11");
    CHECK_CONTAINS(content, "y=22");
    CHECK_CONTAINS(content, "z=3");
    fs::remove(kCfgPath);
}

TEST_CASE(Core_ConfigWriter_AtomicNoTempLeft) {
    WriteAll(kCfgPath, "[A]\nx=1\n");
    std::string error;
    CHECK(CConfigWriter::SetValues(kCfgPath, {{"A", {{"x", "2"}}}}, error));
    CHECK(!fs::exists(kCfgPath + ".tmp"));           // 临时文件已 rename
    fs::remove(kCfgPath);
}

/*==================== SQL 方言 ====================*/

TEST_CASE(Core_SqlDialect_SqlitePrefix) {
    const SqlDialect sql(DbBackend::Sqlite);
    CHECK(sql.IsSqlite());
    CHECK_CONTAINS(sql.ReplacePrefix("users", "name,role"), "INSERT OR REPLACE INTO users(name,role)");
    CHECK_CONTAINS(std::string(sql.AutoIncrementPk()), "AUTOINCREMENT");
}

TEST_CASE(Core_SqlDialect_MysqlPrefix) {
    const SqlDialect sql(DbBackend::MySql);
    CHECK(!sql.IsSqlite());
    CHECK_CONTAINS(sql.ReplacePrefix("users", "name,role"), "REPLACE INTO users(name,role)");
    CHECK_NOT_CONTAINS(sql.ReplacePrefix("users", "name"), "INSERT OR REPLACE");
    CHECK_CONTAINS(std::string(sql.AutoIncrementPk()), "AUTO_INCREMENT");
}

TEST_CASE(Core_SqlDialect_ColumnExists) {
    const SqlDialect sqlite(DbBackend::Sqlite);
    const SqlDialect mysql(DbBackend::MySql);
    // sqlite：列名必须出现在**第 1 列**（与 mysql 的 information_schema 一致），
    // 否则调用方按"第 1 列是列名"读取会越界
    CHECK_CONTAINS(sqlite.ColumnExistsSql("media", "thumb"), "thumb");
    CHECK(sqlite.ColumnExistsSql("media", "thumb").rfind("SELECT", 0) == 0);   // 以 SELECT 开头
    CHECK_NOT_CONTAINS(sqlite.ColumnExistsSql("media", "thumb"), "PRAGMA table_info");
    CHECK_CONTAINS(sqlite.ColumnExistsSql("media", "thumb"), "media");
    CHECK(!mysql.ColumnExistsSql("media", "thumb").empty());
    CHECK_NOT_CONTAINS(mysql.ColumnExistsSql("media", "thumb"), "PRAGMA");
    CHECK_CONTAINS(mysql.ColumnExistsSql("media", "thumb"), "thumb");
}

TEST_CASE(Core_SqlDialect_UnixTimeHelpers) {
    const SqlDialect sqlite(DbBackend::Sqlite);
    const SqlDialect mysql(DbBackend::MySql);
    CHECK(!sqlite.UnixToMonth("taken").empty());
    CHECK(!sqlite.UnixToDay("taken").empty());
    CHECK(!mysql.UnixToMonth("taken").empty());
    CHECK(!mysql.UnixToDay("taken").empty());
    CHECK_CONTAINS(sqlite.UnixToMonth("taken"), "strftime");       // sqlite 方言
    CHECK_CONTAINS(sqlite.UnixToMonth("taken"), "taken");
    CHECK_CONTAINS(mysql.UnixToMonth("taken"), "DATE_FORMAT");     // mysql 方言
    CHECK_CONTAINS(mysql.UnixToDay("taken"), "FROM_UNIXTIME");
}

TEST_CASE(Core_SqlDialect_FormatLatLon) {
    const SqlDialect sqlite(DbBackend::Sqlite);
    const std::string expr = sqlite.FormatLatLon("latitude", "longitude");
    CHECK_CONTAINS(expr, "latitude");
    CHECK_CONTAINS(expr, "longitude");
    CHECK(expr.find(',') != std::string::npos);
    const std::string mysqlExpr = DbBackend::MySql == DbBackend::MySql
                                      ? SqlDialect(DbBackend::MySql).FormatLatLon("lat", "lon")
                                      : std::string();
    CHECK_CONTAINS(mysqlExpr, "CONCAT");                           // mysql 方言用 CONCAT
    CHECK_CONTAINS(mysqlExpr, "lat");
}

/*==================== 口令校验（复杂度已移除） ====================*/

TEST_CASE(Core_PasswordStrength_NoComplexity) {
    CAuthManager auth;
    std::string error;
    // 复杂度校验已移除：任意非空口令都通过（含短口令、纯数字）
    CHECK(auth.CheckPasswordStrength("short", error));
    CHECK(auth.CheckPasswordStrength("12345678", error));
    CHECK(auth.CheckPasswordStrength("1234567890", error));
    CHECK(error.empty());
    // 空口令仍然拒绝
    CHECK(!auth.CheckPasswordStrength("", error));
    CHECK_CONTAINS(error, "不能为空");
}

/*==================== 用户界面偏好（账号级） ====================*/

TEST_CASE(Core_UserPrefs_RoundTrip) {
    CAuthManager auth;
    const std::string file = "/tmp/linas_test_user_prefs.db";
    std::error_code ec;
    fs::remove(file, ec);
    fs::remove(file + "-wal", ec);
    fs::remove(file + "-shm", ec);
    DbConfig cfg;
    cfg.backend = DbBackend::Sqlite;
    cfg.file = file;
    CHECK(auth.Open(cfg));

    std::string error;
    CHECK(auth.CreateUser("alice", "pw", "user", false, error));
    CHECK(auth.UserPrefs("alice").empty());

    CHECK(auth.SetUserPrefs("alice", {{"theme", "midnight"}, {"accent", "#38e1c4"}},
                            error));
    auto prefs = auth.UserPrefs("alice");
    CHECK_EQ(prefs.size(), static_cast<size_t>(2));
    CHECK_EQ(prefs["theme"], std::string("midnight"));
    CHECK_EQ(prefs["accent"], std::string("#38e1c4"));

    // 显式恢复默认：空值也落库，表示「已配置、使用主题默认」
    CHECK(auth.SetUserPrefs("alice", {{"theme", "paper"}, {"accent", ""}}, error));
    prefs = auth.UserPrefs("alice");
    CHECK_EQ(prefs.size(), static_cast<size_t>(2));
    CHECK_EQ(prefs["theme"], std::string("paper"));
    CHECK_EQ(prefs["accent"], std::string(""));

    CHECK(!auth.SetUserPrefs("nobody", {{"theme", "paper"}}, error));
    CHECK(!error.empty());
}

/*==================== 审计保留期 ====================*/

TEST_CASE(Core_AuditRetention_DefaultAndSet) {
    CAuthManager auth;
    CHECK_EQ(auth.AuditRetentionDays(), 90);          // 默认 90 天
    auth.SetAuditRetentionDays(0);
    CHECK_EQ(auth.AuditRetentionDays(), 0);           // 0 = 永久保留
    CHECK_EQ(auth.PruneAudit(0), 0);                  // 永久保留时不清库
}

TEST_CASE(Core_AuditSummary_DailyBuckets) {
    CAuthManager auth;
    const std::string file = "/tmp/linas_test_audit_sum.db";
    std::error_code ec;
    fs::remove(file, ec);
    fs::remove(file + "-wal", ec);
    fs::remove(file + "-shm", ec);
    DbConfig cfg;
    cfg.backend = DbBackend::Sqlite;
    cfg.file = file;
    CHECK(auth.Open(cfg));
    auth.Audit("alice", "login", "", true);
    auth.Audit("alice", "login", "", false, "bad password");
    auth.Audit("bob", "share.create", "share", true);
    auth.Audit("", "login", "", false, "unknown user");

    CAuthManager::AuditSummary sum;
    CHECK(auth.SummarizeAudit(7, sum));
    CHECK_EQ(sum.days, 7);
    CHECK_EQ(sum.daily.size(), static_cast<size_t>(7));
    CHECK_EQ(sum.total, static_cast<long long>(4));
    CHECK_EQ(sum.ok, static_cast<long long>(2));
    CHECK_EQ(sum.fail, static_cast<long long>(2));
    CHECK_EQ(sum.daily.back().total, static_cast<long long>(4));   // 全部落在今天
    CHECK_EQ(sum.daily.back().fail, static_cast<long long>(2));
    CHECK_EQ(sum.daily.front().total, static_cast<long long>(0));  // 空白日补零
    CHECK_EQ(sum.actions.at(0).name, std::string("login"));
    CHECK_EQ(sum.actions.at(0).count, static_cast<long long>(3));
    CHECK_EQ(sum.users.at(0).name, std::string("alice"));
    CHECK_EQ(sum.users.at(0).count, static_cast<long long>(2));
    CHECK_EQ(sum.users.size(), static_cast<size_t>(3));            // 匿名失败也占一桶

    // 范围参数截断：0 → 1 天，过大 → 90 天
    CHECK(auth.SummarizeAudit(0, sum));
    CHECK_EQ(sum.days, 1);
    CHECK(auth.SummarizeAudit(365, sum));
    CHECK_EQ(sum.days, 90);

    auth.Stop();
    fs::remove(file, ec);
}

namespace {

std::vector<MetricPoint> MakeSamples(int count, int64_t t0, int64_t stepSec,
                                     long long filesBase, long long bytesBase) {
    std::vector<MetricPoint> out;
    for(int i = 0; i < count; ++i) {
        MetricPoint p;
        p.ts = t0 + static_cast<int64_t>(i) * stepSec;
        p.mediaFiles = filesBase + i;
        p.mediaBytes = bytesBase + i * 100;
        p.diskUsed = 1000 + i;
        p.diskTotal = 10000;
        out.push_back(p);
    }
    return out;
}

} // namespace

TEST_CASE(Core_MetricsBucket_EmptyInput) {
    CHECK(BucketMetricSamples({}, 0, 100, 10).empty());
}

TEST_CASE(Core_MetricsBucket_SinglePoint) {
    const auto samples = MakeSamples(1, 1000, 10, 1, 100);
    const auto buckets = BucketMetricSamples(samples, 1000, 1000, 10);
    CHECK_EQ(buckets.size(), static_cast<size_t>(1));
    CHECK_EQ(buckets[0].ts, static_cast<int64_t>(1000));
    CHECK_EQ(buckets[0].mediaFiles, static_cast<long long>(1));
}

TEST_CASE(Core_MetricsBucket_AverageWithinBucket) {
    // 100 秒区间、5 个桶 → 每桶 20 秒；每次采 10 秒 → 每桶 2 个点
    const auto samples = MakeSamples(20, 0, 5, 0, 0);
    const auto buckets = BucketMetricSamples(samples, 0, 100, 5);
    CHECK(buckets.size() >= 4);
    // 第一桶（ts 0..19s）应含 4 个点：均值 mediaFiles = (0+1+2+3)/4 = 1
    CHECK_EQ(buckets[0].mediaFiles, static_cast<long long>(1));
    CHECK_EQ(buckets[0].diskTotal, static_cast<long long>(10000));
}

TEST_CASE(Core_MetricsBucket_FiltersOutOfRange) {
    const auto samples = MakeSamples(10, 0, 100, 0, 0);   // 0,100,...,900
    const auto buckets = BucketMetricSamples(samples, 200, 400, 10);
    for(const auto& b : buckets) {
        CHECK(b.ts >= 200 && b.ts <= 400);
    }
    CHECK(!buckets.empty());
}

TEST_CASE(Core_MetricsBucket_ZeroPointsTreatedAsOne) {
    const auto samples = MakeSamples(5, 0, 10, 0, 0);
    const auto buckets = BucketMetricSamples(samples, 0, 40, 0);
    CHECK_EQ(buckets.size(), static_cast<size_t>(1));     // points<=0 → 单桶
    CHECK_EQ(buckets[0].mediaFiles, static_cast<long long>(2));  // (0+1+2+3+4)/5
}
