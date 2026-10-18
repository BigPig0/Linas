#include "geo_index.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>

#include "log.h"

namespace linas {

namespace {

constexpr double kEarthRadiusKm = 6371.0;
constexpr double kPi = 3.14159265358979323846;

std::string Trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while(b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n'))
        ++b;
    while(e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r'
                    || s[e - 1] == '\n'))
        --e;
    return s.substr(b, e - b);
}

/** 分隔符：逗号 / 制表符 / 分号 中第一个出现的 */
std::vector<std::string> SplitLine(const std::string& line) {
    char sep = 0;
    for(char c : line) {
        if(c == ',' || c == '\t' || c == ';') {
            sep = c;
            break;
        }
    }
    std::vector<std::string> out;
    if(sep == 0) {
        out.push_back(Trim(line));
        return out;
    }
    std::string cur;
    for(char c : line) {
        if(c == sep) {
            out.push_back(Trim(cur));
            cur.clear();
        } else {
            cur += c;
        }
    }
    out.push_back(Trim(cur));
    return out;
}

double DistanceKm(double lat1, double lon1, double lat2, double lon2) {
    const double dLat = (lat2 - lat1) * kPi / 180.0;
    const double dLon = (lon2 - lon1) * kPi / 180.0;
    const double a = std::sin(dLat / 2) * std::sin(dLat / 2)
                     + std::cos(lat1 * kPi / 180.0) * std::cos(lat2 * kPi / 180.0)
                           * std::sin(dLon / 2) * std::sin(dLon / 2);
    return 2 * kEarthRadiusKm * std::asin(std::min(1.0, std::sqrt(a)));
}

} // namespace

int CGeoIndex::BucketKey(int latBucket, int lonBucket) {
    return (latBucket + 90) * 360 + (lonBucket + 180);
}

bool CGeoIndex::Load(const std::string& path, std::string& error) {
    error.clear();
    m_places.clear();
    m_grid.clear();
    if(path.empty()) {
        error = "未配置 geoDbPath";
        return false;
    }

    std::ifstream in(path);
    if(!in.is_open()) {
        error = "无法读取地点表: " + path;
        return false;
    }

    size_t lineNo = 0;
    size_t skipped = 0;
    std::string line;
    while(std::getline(in, line)) {
        lineNo++;
        const std::string trimmed = Trim(line);
        if(trimmed.empty() || trimmed[0] == '#')
            continue;
        const auto fields = SplitLine(trimmed);
        if(fields.size() < 3) {
            skipped++;
            continue;
        }
        char* endLat = nullptr;
        char* endLon = nullptr;
        const double lat = std::strtod(fields[0].c_str(), &endLat);
        const double lon = std::strtod(fields[1].c_str(), &endLon);
        if(endLat == fields[0].c_str() || endLon == fields[1].c_str() || lat < -90 || lat > 90
           || lon < -180 || lon > 180) {
            skipped++;
            continue;
        }
        // 名称取第 3 列；若名称中含分隔符（未加引号），拼接剩余列
        std::string name = fields[2];
        for(size_t i = 3; i < fields.size(); ++i)
            name += "," + fields[i];

        Place place;
        place.lat = lat;
        place.lon = lon;
        place.name = name;
        const size_t index = m_places.size();
        m_places.push_back(std::move(place));
        m_grid[BucketKey(static_cast<int>(std::floor(lat)),
                         static_cast<int>(std::floor(lon)))]
            .push_back(index);
    }

    if(skipped > 0)
        LINAS_WARN("地点表 %s：跳过 %zu 行无效数据", path.c_str(), skipped);
    if(m_places.empty()) {
        error = "地点表为空或格式不正确（应为 纬度,经度,名称）";
        return false;
    }
    return true;
}

std::string CGeoIndex::Nearest(double latitude, double longitude, double maxKm) const {
    if(m_places.empty() || maxKm <= 0)
        return std::string();
    if(latitude < -90 || latitude > 90 || longitude < -180 || longitude > 180)
        return std::string();

    // 半径换算为纬度跨度；经度跨度按当前纬度放大（越靠近极点越大）
    const double latSpan = maxKm / 111.0 + 0.01;
    const double cosLat = std::max(0.05, std::cos(latitude * kPi / 180.0));
    const double lonSpan = maxKm / (111.0 * cosLat) + 0.01;

    const int latFrom = static_cast<int>(std::floor(latitude - latSpan));
    const int latTo = static_cast<int>(std::floor(latitude + latSpan));
    const int lonFrom = static_cast<int>(std::floor(longitude - lonSpan));
    const int lonTo = static_cast<int>(std::floor(longitude + lonSpan));

    double best = maxKm;
    std::string bestName;
    for(int latB = latFrom; latB <= latTo; ++latB) {
        for(int lonB = lonFrom; lonB <= lonTo; ++lonB) {
            // 经度环绕
            int wrapped = lonB;
            while(wrapped < -180) wrapped += 360;
            while(wrapped > 179) wrapped -= 360;
            auto it = m_grid.find(BucketKey(latB, wrapped));
            if(it == m_grid.end())
                continue;
            for(size_t index : it->second) {
                const Place& place = m_places[index];
                const double distance = DistanceKm(latitude, longitude, place.lat, place.lon);
                if(distance <= best) {
                    best = distance;
                    bestName = place.name;
                }
            }
        }
    }
    return bestName;
}

} // namespace linas
