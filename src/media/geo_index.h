#pragma once

#include <string>
#include <unordered_map>
#include <vector>

namespace linas {

/**
 * 离线反向地理编码（无网络依赖）。
 *
 * 从本地 CSV 载入「地点表」（每行 `纬度,经度,名称`，`#` 开头为注释；
 * 也接受制表符/分号分隔），用 ~1° 网格索引加速最近邻查询：
 * 给定经纬度，在 `maxKm` 半径内找最近地点名称；找不到则返回空串（调用方回退到坐标）。
 *
 * 配置（linas.conf）：
 *   [Media] geoDbPath   = /path/to/places.csv   （空 = 关闭）
 *   [Media] geoRadiusKm = 50                    （最近邻搜索半径）
 */
class CGeoIndex {
public:
    /** 载入地点表；失败返回 false（error 给原因）。可重复调用以替换。 */
    bool Load(const std::string& path, std::string& error);
    bool Loaded() const { return !m_places.empty(); }
    size_t Size() const { return m_places.size(); }
    /** 最近地点名称（半径内无结果返回空串） */
    std::string Nearest(double latitude, double longitude, double maxKm) const;

private:
    struct Place {
        double      lat = 0;
        double      lon = 0;
        std::string name;
    };
    static int BucketKey(int latBucket, int lonBucket);
    std::vector<Place>                        m_places;
    std::unordered_map<int, std::vector<size_t>> m_grid;   // 1° 网格桶 -> 地点下标
};

} // namespace linas
