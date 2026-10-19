#include "metrics_bucket.h"

#include <algorithm>

namespace linas {

namespace {

struct Accum {
    int64_t   ts = 0;
    long long count = 0;
    long long files = 0;
    long long bytes = 0;
    long long used = 0;
    long long total = 0;
};

} // namespace

std::vector<MetricPoint> BucketMetricSamples(const std::vector<MetricPoint>& samples,
                                            int64_t from, int64_t to, int points) {
    std::vector<MetricPoint> out;
    if(samples.empty())
        return out;
    if(points <= 0)
        points = 1;
    const int64_t span = to > from ? (to - from) : 1;
    const int64_t bucket = std::max<int64_t>(1, span / points);

    std::vector<Accum> buckets;
    for(const auto& s : samples) {
        if(s.ts < from || s.ts > to)
            continue;
        size_t index = static_cast<size_t>((s.ts - from) / bucket);
        if(index >= static_cast<size_t>(points))
            index = static_cast<size_t>(points) - 1;      // 区间右端点归入最后一桶
        if(buckets.size() <= index)
            buckets.resize(index + 1);
        Accum& b = buckets[index];
        b.ts = s.ts;                       // 取桶内最后一个时间戳
        b.count++;
        b.files += s.mediaFiles;
        b.bytes += s.mediaBytes;
        b.used += s.diskUsed;
        b.total += s.diskTotal;
    }
    for(const auto& b : buckets) {
        if(b.count == 0)
            continue;
        MetricPoint p;
        p.ts = b.ts;
        p.mediaFiles = b.files / b.count;
        p.mediaBytes = b.bytes / b.count;
        p.diskUsed = b.used / b.count;
        p.diskTotal = b.total / b.count;
        out.push_back(p);
    }
    return out;
}

} // namespace linas
