#pragma once

#include <cstdint>
#include <vector>

namespace linas {

/** 一次容量/索引采样（与 CMetadataStore::MetricSample 同构，便于纯逻辑测试）。 */
struct MetricPoint {
    int64_t   ts = 0;
    long long mediaFiles = 0;
    long long mediaBytes = 0;
    long long diskUsed = 0;
    long long diskTotal = 0;
};

/**
 * 把采样点按时间分桶取平均（趋势图用）。
 *
 * @param samples 升序采样点
 * @param from    区间起点（unix 秒）
 * @param to      区间终点（unix 秒）
 * @param points  期望点数（桶数），<=0 时按 1 处理
 * @return 每桶一条（桶内取平均；空桶不产出；ts 取桶内最后一个采样点）
 */
std::vector<MetricPoint> BucketMetricSamples(const std::vector<MetricPoint>& samples,
                                            int64_t from, int64_t to, int points);

} // namespace linas
