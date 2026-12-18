#include "exif_parser.h"

#include <ctime>

#include "exif.h" // easyexif

namespace linas {

namespace {

// easyexif 返回 "YYYY:MM:DD HH:MM:SS"（可能附带时区偏移）。
int64_t ParseDateTime(const std::string& text) {
    if(text.size() < 19)
        return 0;

    std::tm tm{};
    if(std::sscanf(text.c_str(), "%d:%d:%d %d:%d:%d",
                   &tm.tm_year, &tm.tm_mon, &tm.tm_mday,
                   &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6) {
        return 0;
    }
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    tm.tm_isdst = -1;
    return static_cast<int64_t>(std::mktime(&tm));
}

} // namespace

bool CExifParser::Parse(const char* data, int length, Info& info) {
    if(data == nullptr || length <= 0)
        return false;

    easyexif::EXIFInfo exif;
    if(exif.parseFrom(reinterpret_cast<const unsigned char*>(data),
                      static_cast<unsigned>(length)) != PARSE_EXIF_SUCCESS) {
        return false;
    }

    info.make = exif.Make;
    info.model = exif.Model;
    info.latitude = exif.GeoLocation.Latitude;
    info.longitude = exif.GeoLocation.Longitude;
    info.orientation = static_cast<int>(exif.Orientation);

    if(!exif.DateTimeOriginal.empty())
        info.taken = ParseDateTime(exif.DateTimeOriginal);
    else
        info.taken = ParseDateTime(exif.DateTime);

    return true;
}

} // namespace linas
