#include "video_parser.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <regex>
#include <vector>

namespace fs = std::filesystem;

namespace linas {

namespace {

std::string ToLower(const std::string& in) {
    std::string out = in;
    for(char& c : out)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string Trim(const std::string& in) {
    // 注意：只能用 ASCII 字符集。find_first/last_not_of 是按**字节**比较的，
    // 若把多字节 UTF-8 标点放进集合，会把汉字的最后一个字节当成"分隔符"切掉。
    static const char* kWs = " \t\r\n._-:()[]";
    const size_t b = in.find_first_not_of(kWs);
    if(b == std::string::npos)
        return std::string();
    const size_t e = in.find_last_not_of(kWs);
    return in.substr(b, e - b + 1);
}

bool HasCjk(const std::string& text) {
    for(size_t i = 0; i + 2 < text.size(); ++i) {
        const auto b0 = static_cast<unsigned char>(text[i]);
        if(b0 >= 0xE4 && b0 <= 0xE9) {                 // 常见 CJK 起始字节
            const auto b1 = static_cast<unsigned char>(text[i + 1]);
            const auto b2 = static_cast<unsigned char>(text[i + 2]);
            if(b1 >= 0x80 && b2 >= 0x80)
                return true;
        }
    }
    return false;
}

/** 发布组/规格标记：出现即视为"片名结束" */
const char* const kReleaseTokens[] = {
    "2160p", "1080p", "1080i", "720p", "576p", "480p", "uhd", "4k",
    "bluray", "blu-ray", "bdrip", "brrip", "bd", "web-dl", "webdl", "webrip", "web",
    "hdtv", "remux", "dvdrip", "hdrip", "hdcam", "camrip",
    "x264", "x265", "h264", "h265", "h.264", "h.265", "hevc", "avc", "av1",
    "10bit", "8bit", "60fps", "hdr", "dovi", "dolby", "vision", "imax",
    "atmos", "truehd", "dts", "dts-hd", "ac3", "aac", "flac", "ddp", "dd5.1",
    "国语", "粤语", "英语", "日语", "中字", "中英", "字幕", "双语", "双字",
    "chs", "cht", "eng", "完整版", "导演剪辑", "加长版", "未删减",
    "v2", "v3", "proper", "repack", "internal",
};

/** 中文发行说明片段：出现即说明片名已结束（如"特效中英字幕"/"国粤双语"） */
bool IsDescriptionSegment(const std::string& word) {
    static const char* const kHints[] = {"字幕", "特效", "中英", "双语", "国粤", "国语",
                                         "粤语", "英语", "中字", "中文", "配音", "高清",
                                         "蓝光", "完整版", "导演剪辑", "加长", "修复",
                                         "重制", "合集", "无水印", "花絮", "导评"};
    for(const char* hint : kHints) {
        if(word.find(hint) != std::string::npos)
            return true;
    }
    return false;
}

bool IsReleaseToken(const std::string& word) {
    const std::string lower = ToLower(word);
    if(lower.empty())
        return false;
    for(const char* token : kReleaseTokens) {
        if(lower == token)
            return true;
    }
    return false;
}

/** 在文本里找年份（1900-2030），返回位置与年份；找不到返回 npos。
 *  手写扫描：std::regex 的 ECMAScript 方言不支持 lookbehind，且要排除
 *  `1920x1080` 这类分辨率里的"像年份"数字。 */
std::pair<size_t, int> FindYear(const std::string& text) {
    for(size_t i = 0; i + 4 <= text.size(); ++i) {
        if(!std::isdigit(static_cast<unsigned char>(text[i])))
            continue;
        // 必须是 4 位数字的起点
        if(i > 0 && std::isdigit(static_cast<unsigned char>(text[i - 1])))
            continue;
        if(!(std::isdigit(static_cast<unsigned char>(text[i + 1]))
             && std::isdigit(static_cast<unsigned char>(text[i + 2]))
             && std::isdigit(static_cast<unsigned char>(text[i + 3]))))
            continue;
        if(i + 4 < text.size()) {
            const char next = text[i + 4];
            if(std::isdigit(static_cast<unsigned char>(next)))
                continue;                       // 5 位以上数字
            if(next == 'x' || next == 'X' || next == 'p' || next == 'P'
               || next == 'i' || next == 'I')
                continue;                       // 1920x1080 / 1080p / 576i
        }
        const int year = std::atoi(text.substr(i, 4).c_str());
        if(year >= 1900 && year <= 2030)
            return {i, year};
    }
    return {std::string::npos, 0};
}

/** 按 '.' / '_' / 空白切成段（保留连字符，片名里可能需要） */
std::vector<std::string> SplitSegments(const std::string& text) {
    std::vector<std::string> out;
    std::string cur;
    for(char c : text) {
        if(c == '.' || c == '_' || c == ' ' || c == '\t') {
            if(!cur.empty()) {
                out.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if(!cur.empty())
        out.push_back(cur);
    return out;
}

/** 纯数字括号编号：[08] / 【08】 / (08) / （08）；排除年份与常见分辨率。 */
int FindBracketEpisode(const std::string& text) {
    static const std::regex kNumBracket(
        R"((?:\[|【|（|\()\s*(\d{1,3})\s*(?:\]|】|）|\)))");
    std::smatch match;
    std::string rest = text;
    while(std::regex_search(rest, match, kNumBracket)) {
        const int n = std::atoi(match.str(1).c_str());
        const bool resolution = (n == 480 || n == 576 || n == 720
                                 || n == 1080 || n == 2160);
        const bool year = (n >= 1900 && n <= 2030);
        if(n > 0 && !resolution && !year)
            return n;
        rest = match.suffix().str();
    }
    return 0;
}

/**
 * 目录名回显编号：`霹雳...Ⅱ/【PL38】霹雳...Ⅱ02.rmvb`。
 * 要求文件名里出现父目录名，其后是 1-3 位数字（排除年份/分辨率）。
 */
int FindParentEchoEpisode(const std::string& stem, const std::string& parent) {
    if(parent.empty())
        return 0;
    const size_t pos = stem.rfind(parent);
    if(pos == std::string::npos)
        return 0;
    const std::string rest = stem.substr(pos + parent.size());
    size_t i = 0;
    while(i < rest.size() && (rest[i] == ' ' || rest[i] == '.' || rest[i] == '_'
                              || rest[i] == '-' || rest[i] == '[' || rest[i] == ']'))
        ++i;
    size_t j = i;
    while(j < rest.size() && std::isdigit(static_cast<unsigned char>(rest[j])))
        ++j;
    const size_t len = j - i;
    if(len < 1 || len > 3)
        return 0;                         // 4 位通常是年份/分辨率
    const int n = std::atoi(rest.substr(i, len).c_str());
    if(n <= 0 || (n >= 1900 && n <= 2030))
        return 0;
    return n;
}

/** 去掉尾部括号备注，如 "阿凡达 (2009)" / "阿凡达（2009）"（UTF-8 安全） */
std::string StripTrailingParens(std::string text) {
    for(int round = 0; round < 3; ++round) {
        const std::string kCloseCn = "\xEF\xBC\x89";     // ）
        const std::string kOpenCn = "\xEF\xBC\x88";      // （
        size_t cut = std::string::npos;
        if(!text.empty() && text.back() == ')') {
            const size_t open = text.rfind('(');
            if(open != std::string::npos)
                cut = open;
        } else if(text.size() >= 3 && text.compare(text.size() - 3, 3, kCloseCn) == 0) {
            const size_t open = text.rfind(kOpenCn);
            if(open != std::string::npos)
                cut = open;
        }
        if(cut == std::string::npos)
            break;
        text = text.substr(0, cut);
    }
    return text;
}

} // namespace

std::string CleanVideoTitle(const std::string& raw) {
    std::string text = raw;
    // 1) 形如 "[中文名].English.Name.2019..." 或 "【中文名】..."：优先取括号里的中文名
    const size_t open = text.find_first_of("[【");
    if(open == 0) {
        const size_t close = text.find_first_of("]】", open + 1);
        if(close != std::string::npos && close > open + 1) {
            std::string inner = text.substr(open + 1, close - open - 1);
            if(HasCjk(inner))
                return Trim(StripTrailingParens(inner));
        }
    }
    // 形如 "《片名》720p.BD中文字幕"：书名号里就是片名
    {
        const std::string kOpen = "\xE3\x80\x8A";      // 《
        const std::string kClose = "\xE3\x80\x8B";     // 》
        if(text.compare(0, kOpen.size(), kOpen) == 0) {
            const size_t close = text.find(kClose);
            if(close != std::string::npos && close > kOpen.size()) {
                const std::string inner = text.substr(kOpen.size(), close - kOpen.size());
                // 去掉书名号内的语言/版本标签：[国语]、【粤语】等
                std::string cleaned;
                size_t i = 0;
                while(i < inner.size()) {
                    if(inner[i] == '[') {
                        const size_t e = inner.find(']', i + 1);
                        if(e != std::string::npos) { i = e + 1; continue; }
                    }
                    if(inner.compare(i, 3, "【") == 0) {
                        const size_t e = inner.find("】", i + 3);
                        if(e != std::string::npos) { i = e + 3; continue; }
                    }
                    cleaned.push_back(inner[i]);
                    ++i;
                }
                if(HasCjk(cleaned))
                    return Trim(StripTrailingParens(cleaned));
            }
        }
    }
    // 去掉开头的 "Top176 " 这类榜单编号
    {
        static const std::regex kTop(R"(^top\s*\d+[\s._-]+)", std::regex::icase);
        text = std::regex_replace(text, kTop, "");
    }

    // 非开头的方括号组（[HDR+杜比视界][IMAX满屏版] 之类）直接去掉。
    // 手写 UTF-8 安全扫描：不能按字节用字符类匹配，否则会把多字节汉字切坏。
    {
        std::string stripped;
        size_t i = 0;
        int depth = 0;
        while(i < text.size()) {
            const auto c = static_cast<unsigned char>(text[i]);
            if(c == '[') {
                ++depth;
                ++i;
                continue;
            }
            if(c == ']') {
                if(depth > 0)
                    --depth;
                ++i;
                continue;
            }
            // 【 = E3 80 90, 】 = E3 80 91
            if(c == 0xE3 && i + 2 < text.size()
               && static_cast<unsigned char>(text[i + 1]) == 0x80
               && static_cast<unsigned char>(text[i + 2]) == 0x90) {
                ++depth;
                i += 3;
                continue;
            }
            if(c == 0xE3 && i + 2 < text.size()
               && static_cast<unsigned char>(text[i + 1]) == 0x80
               && static_cast<unsigned char>(text[i + 2]) == 0x91) {
                if(depth > 0)
                    --depth;
                i += 3;
                continue;
            }
            if(depth == 0)
                stripped.push_back(text[i]);
            ++i;
        }
        text = stripped;
    }

    // 2) 截断到年份之前（年份之后是 1080p/BluRay 之类）
    const auto [yearPos, year] = FindYear(text);
    (void)year;
    if(yearPos != std::string::npos && yearPos > 0)
        text = text.substr(0, yearPos);

    // 3) 逐段扫描：遇到发布标记就停
    const std::vector<std::string> segments = SplitSegments(text);
    std::string kept;
    for(const auto& seg : segments) {
        if(IsReleaseToken(seg) || IsDescriptionSegment(seg))
            break;                             // 说明性片段：片名到此结束（不并入）
        if(!kept.empty())
            kept += " ";
        kept += seg;
    }
    text = kept.empty() ? text : kept;

    // 4) 去掉残留的方括号与结尾括号备注
    text = StripTrailingParens(text);
    std::string cleaned;
    for(char c : text) {
        if(c == '[' || c == ']' || c == '【' || c == '】')
            continue;
        cleaned.push_back(c);
    }
    cleaned = Trim(cleaned);
    // 中文片名里常见的 "：" 保留；把下划线/多余点换成空格
    for(char& c : cleaned) {
        if(c == '.')
            c = ' ';
    }
    // 折叠空白
    std::string out;
    bool lastSpace = false;
    for(char c : cleaned) {
        const bool space = (c == ' ' || c == '\t');
        if(space && lastSpace)
            continue;
        out.push_back(space ? ' ' : c);
        lastSpace = space;
    }
    return Trim(out);
}

std::string SeriesKeyOf(const std::string& name) {
    const std::string lower = ToLower(Trim(name));
    std::string out;
    bool lastSpace = false;
    for(char c : lower) {
        const bool space = (c == ' ' || c == '\t' || c == '.' || c == '_');
        if(space) {
            if(!out.empty() && !lastSpace)
                out.push_back(' ');
            lastSpace = true;
            continue;
        }
        out.push_back(c);
        lastSpace = false;
    }
    while(!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

bool IsVideoExtension(const std::string& ext) {
    static const char* const kList[] = {".mkv", ".mp4", ".m4v", ".avi", ".mov",
                                        ".ts",  ".m2ts", ".mts", ".wmv", ".flv",
                                        ".webm", ".mpg", ".mpeg", ".rmvb", ".iso"};
    const std::string lower = ToLower(ext);
    for(const char* item : kList) {
        if(lower == item)
            return true;
    }
    return false;
}

bool IsAudioExtension(const std::string& ext) {
    static const char* const kList[] = {".mp3", ".flac", ".m4a", ".aac", ".ogg", ".oga",
                                       ".opus", ".wav", ".ape", ".wma", ".aiff"};
    const std::string lower = ToLower(ext);
    for(const char* item : kList) {
        if(lower == item)
            return true;
    }
    return false;
}

AudioInfo ParseAudioPath(const std::string& root, const std::string& fsPath) {
    AudioInfo info;
    std::error_code ec;
    fs::path rel = fs::relative(fs::path(fsPath), fs::path(root), ec);
    if(ec || rel.empty())
        rel = fs::path(fsPath).filename();
    std::vector<std::string> parts;
    for(const auto& part : rel)
        parts.push_back(part.string());
    if(parts.empty())
        return info;
    const std::string file = parts.back();
    parts.pop_back();
    // Artist/Album/NN - Title.ext
    if(parts.size() >= 2) {
        info.album = Trim(parts.back());
        info.artist = Trim(parts[parts.size() - 2]);
    } else if(parts.size() == 1) {
        info.artist = Trim(parts.front());
    }
    std::string stem = fs::path(file).stem().string();
    // 去掉前导曲目号：01 / 01. / 01- / 1_
    {
        static const std::regex kTrack(R"(^\s*(\d{1,3})\s*[-._)]?\s+(.+)$)");
        std::smatch match;
        if(std::regex_match(stem, match, kTrack)) {
            info.trackNo = std::atoi(match.str(1).c_str());
            stem = match.str(2);
        }
    }
    // 去艺术家前缀（"Artist - Title"）
    const size_t dash = stem.find(" - ");
    if(dash != std::string::npos && info.artist.empty()) {
        info.artist = Trim(stem.substr(0, dash));
        stem = stem.substr(dash + 3);
    } else if(dash != std::string::npos && !info.artist.empty()) {
        stem = stem.substr(dash + 3);
    }
    info.title = Trim(stem);
    return info;
}

/** 去掉所有括号组：[..]、【..】、(..)、（..）（UTF-8 安全）。 */
std::string StripBracketGroups(const std::string& text) {
    const std::string kCnOpen = "【", kCnClose = "】";
    const std::string kFullOpen = "（", kFullClose = "）";
    std::string out;
    size_t i = 0;
    while(i < text.size()) {
        std::string close;
        size_t openLen = 1;
        if(text[i] == '[') {
            close = "]";
        } else if(text[i] == '(') {
            close = ")";
        } else if(i + 3 <= text.size() && text.compare(i, 3, kCnOpen) == 0) {
            close = kCnClose;
            openLen = 3;
        } else if(i + 3 <= text.size() && text.compare(i, 3, kFullOpen) == 0) {
            close = kFullClose;
            openLen = 3;
        }
        if(!close.empty()) {
            const size_t end = text.find(close, i + openLen);
            if(end == std::string::npos) {
                i += openLen;
                continue;
            }
            i = end + close.size();
            continue;
        }
        out.push_back(text[i]);
        ++i;
    }
    return out;
}

/** 去掉“20周年纪念版/全集/完整版”等宣传后缀与季集后缀。 */
std::string StripSeriesSuffix(std::string text) {
    static const std::regex kMarketing(
        R"((?:[0-9]+周年纪念(?:版)?|周年纪念版|纪念版|全集|完整版|修复版|重制版|高清版|国语版|粤语版|双语版|收藏版)\s*$)",
        std::regex::icase);
    // 注意：EP/E 标记前必须有分隔符或位于开头，否则 "Movie"/"The Office" 的结尾 e 会被误删
    static const std::regex kSeasonEp(
        R"((?:第\s*\d+\s*(?:集|季|话|話|回|期)|(?:^|[\s._-]+)(?:ep|e)\s*\d*|[\s._-]+s\d{1,2})\s*$)",
        std::regex::icase);
    // 紧贴文字的发布标记：迪迦奥特曼1080P → 迪迦奥特曼
    static const std::regex kAttachedRelease(
        R"((?:2160p|1080p|1080i|720p|576p|480p|4k|h265|h264|hevc|avc|x265|x264|web-?dl|bluray|bdrip|remux)\s*$)",
        std::regex::icase);
    text = Trim(text);
    for(int i = 0; i < 4; ++i) {
        const std::string next = Trim(std::regex_replace(
            Trim(std::regex_replace(
                Trim(std::regex_replace(text, kSeasonEp, "")),
                kAttachedRelease, "")),
            kMarketing, ""));
        if(next == text)
            break;
        text = next;
    }
    return text;
}

/** 剧名清洗：去括号组/平台前缀/发布标记/宣传后缀。 */
std::string CleanSeriesName(const std::string& raw) {
    std::string text = StripBracketGroups(raw);
    if(text.empty())
        return std::string();          // 全是括号组：交给调用方回退目录名
    text = CleanVideoTitle(text);
    if(text.empty())
        return std::string();
    static const std::regex kPlatform(
        R"(^(?:bbc纪录片|bbc|cctv|央视)[\s._-]*)", std::regex::icase);
    text = std::regex_replace(text, kPlatform, "");
    text = StripSeriesSuffix(text);
    return text;
}

/**
 * 剧名来源：优先取文件名里“集号之前”的部分（通常是最干净的剧名），
 * 否则回退到目录名。处理：
 *   [WEBHD.co]海尔兄弟20周年纪念版第064集… → 海尔兄弟
 *   Tom.and.Jerry.EP01…              → Tom and Jerry
 *   地球脉动…SE01.01                  → 地球脉动（目录里的 BBC 前缀被丢弃）
 *   第15集-梦幻疾走.mkv（前缀为空）      → 目录名清洗后：迪迦奥特曼
 */
std::string DeriveSeriesName(const std::string& stem,
                             const std::vector<std::string>& parts) {
    static const std::regex kMarkers[] = {
        std::regex(R"(第\s*\d+\s*(?:集|话|話|回|期))"),
        std::regex(R"(\b(?:ep|e)\s*\d{1,4}\b)", std::regex::icase),
        std::regex(R"(\bse\s*0*\d{1,2}[\s._-]+0*\d{1,3}\b)", std::regex::icase),
        std::regex(R"(\bs\d{1,2}[\s._-]*e\d{1,4}\b)", std::regex::icase),
        std::regex(R"((?:^|[^\d])\d{1,2}x\d{1,3}(?:[^\d]|$))", std::regex::icase),
        std::regex(R"((?:\[|【|（|\()\s*\d{1,3}\s*(?:\]|】|）|\)))"),
    };
    size_t cut = std::string::npos;
    for(const auto& re : kMarkers) {
        std::smatch m;
        if(std::regex_search(stem, m, re)) {
            const size_t pos = static_cast<size_t>(m.position(0));
            if(pos < cut)
                cut = pos;
        }
    }
    if(cut != std::string::npos && cut > 0) {
        const std::string prefix = CleanSeriesName(stem.substr(0, cut));
        if(prefix.size() >= 2)
            return prefix;
    }
    if(!parts.empty()) {
        const std::string folder = CleanSeriesName(parts.front());
        if(!folder.empty())
            return folder;
    }
    return CleanSeriesName(stem);
}

/**
 * 同一目录里的特别篇/OVA/剧场版：文件名通常包含「剧名 + 副标题」。
 * 例：`【组】【捷德奥特曼】【奥特胶囊导航01】…` → `捷德奥特曼 - 奥特胶囊导航01`
 *     `【组】迪迦奥特曼OV：远古复苏的巨人1080P` → `迪迦奥特曼 - OV：远古复苏的巨人`
 * 文件名里找不到剧名（如英文发行名）时保持原目录标题。
 */
std::string MovieVariantTitle(const std::string& folderRaw, const std::string& stem) {
    std::string base = CleanVideoTitle(folderRaw);
    base = StripSeriesSuffix(StripBracketGroups(base));
    if(base.size() < 2)
        return CleanVideoTitle(folderRaw);
    const size_t found = stem.find(base);
    if(found == std::string::npos)
        return base;
    size_t pos = found + base.size();
    for(;;) {
        if(pos >= stem.size())
            break;
        const char c = stem[pos];
        if(c == ' ' || c == '.' || c == '_' || c == '-' || c == ']' || c == ')') {
            ++pos;
            continue;
        }
        // 多字节右括号按字符串比较（char 常量会截断，导致漏跳）
        if(stem.compare(pos, 3, "】") == 0 || stem.compare(pos, 3, "）") == 0) {
            pos += 3;
            continue;
        }
        break;
    }
    std::string variant;
    if(pos < stem.size()) {
        std::string close;
        size_t openLen = 1;
        if(stem.compare(pos, 3, "【") == 0) {
            close = "】";
            openLen = 3;
        } else if(stem.compare(pos, 3, "（") == 0) {
            close = "）";
            openLen = 3;
        } else if(stem[pos] == '[') {
            close = "]";
        } else if(stem[pos] == '(') {
            close = ")";
        }
        if(!close.empty()) {
            const size_t end = stem.find(close, pos + openLen);
            if(end != std::string::npos)
                variant = stem.substr(pos + openLen, end - pos - openLen);
        }
        if(variant.empty()) {
            size_t end = stem.size();
            for(size_t k = pos; k < stem.size(); ++k) {
                if(stem[k] == '[' || stem[k] == '(') {
                    end = k;
                    break;
                }
                if(stem.compare(k, 3, "【") == 0 || stem.compare(k, 3, "（") == 0) {
                    end = k;
                    break;
                }
            }
            variant = stem.substr(pos, end - pos);
        }
    }
    variant = Trim(StripSeriesSuffix(StripBracketGroups(CleanVideoTitle(variant))));
    bool digitsOnly = !variant.empty();
    for(char c : variant) {
        if(!std::isdigit(static_cast<unsigned char>(c))) {
            digitsOnly = false;
            break;
        }
    }
    if(variant.size() < 2 || digitsOnly || variant == base)
        return base;
    return base + " - " + variant;
}

/**
 * 根目录下的多括号文件名：取有意义的 CJK 括号组拼接。
 * `【组】【捷德奥特曼】【剧场版-心意相通吧!!】【2in1】【BDrip】【1080P】`
 *   → `捷德奥特曼 - 剧场版-心意相通吧!!`
 */
std::string RootBracketTitle(const std::string& stem) {
    auto lowerOf = [](const std::string& text) {
        std::string out = text;
        for(char& c : out)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return out;
    };
    std::vector<std::string> parts;
    size_t i = 0;
    while(i < stem.size()) {
        std::string close;
        size_t openLen = 1;
        if(stem[i] == '[') {
            close = "]";
        } else if(stem[i] == '(') {
            close = ")";
        } else if(stem.compare(i, 3, "【") == 0) {
            close = "】";
            openLen = 3;
        } else if(stem.compare(i, 3, "（") == 0) {
            close = "）";
            openLen = 3;
        } else {
            ++i;
            continue;
        }
        const size_t end = stem.find(close, i + openLen);
        if(end == std::string::npos) {
            i += openLen;
            continue;
        }
        const std::string inner = stem.substr(i + openLen, end - i - openLen);
        const std::string lower = lowerOf(inner);
        const bool junk = lower.find("www") != std::string::npos
            || lower.find("http") != std::string::npos
            || inner.find("制作") != std::string::npos
            || inner.find("字幕") != std::string::npos
            || inner.find("发布") != std::string::npos
            || lower.find("bdrip") != std::string::npos
            || lower.find("web") != std::string::npos
            || lower.find("1080p") != std::string::npos
            || lower.find("2160p") != std::string::npos
            || lower.find("hevc") != std::string::npos
            || lower.find("flac") != std::string::npos
            || lower.find("mkv") != std::string::npos
            || lower.find("2in1") != std::string::npos;
        if(!junk && HasCjk(inner)) {
            const std::string text = Trim(inner);
            if(!text.empty())
                parts.push_back(text);
        }
        i = end + close.size();
    }
    if(parts.empty())
        return std::string();
    std::string out = parts[0];
    for(size_t k = 1; k < parts.size(); ++k)
        out += " - " + parts[k];
    return out;
}

VideoInfo ParseVideoPath(const std::string& root, const std::string& fsPath) {
    VideoInfo info;
    std::error_code ec;
    fs::path rel = fs::relative(fs::path(fsPath), fs::path(root), ec);
    if(ec || rel.empty())
        rel = fs::path(fsPath).filename();
    std::vector<std::string> parts;
    for(const auto& part : rel)
        parts.push_back(part.string());
    if(parts.empty())
        return info;

    const std::string file = parts.back();
    const std::string stem = fs::path(file).stem().string();
    parts.pop_back();

    // ---- 季 / 集：目录 "第N季"/"Season N"，文件名 "第N集"/"SxxExx"/"1x02"/"EP02" ----
    int season = 0;
    for(const auto& dir : parts) {
        static const std::regex kSeasonCn(R"(第\s*(\d+)\s*季)");
        static const std::regex kSeasonEn(R"(^(?:season|se|s)\s*0*(\d{1,2})$)",
                                          std::regex::icase);
        std::smatch match;
        if(std::regex_search(dir, match, kSeasonCn)) {
            season = std::atoi(match.str(1).c_str());
            break;
        }
        if(std::regex_search(dir, match, kSeasonEn)) {
            season = std::atoi(match.str(1).c_str());
            break;
        }
    }
    int episode = 0;
    {
        static const std::regex kEpCn(R"(第\s*(\d+)\s*(?:集|话|話|回|期))");
        static const std::regex kEpSxxEyy(R"(s(\d{1,2})[\s._-]*e(\d{1,4}))",
                                          std::regex::icase);
        // 必须两侧都不是数字：否则 1280x720 这类分辨率会被误判成 "80x720"（第80季第720集）
        static const std::regex kEpNxM(R"((?:^|[^\d])(\d{1,2})x(\d{1,3})(?:[^\d]|$))",
                                       std::regex::icase);
        static const std::regex kEpWord(R"(\b(?:ep|e|episode)\s*(\d{1,4})\b)",
                                        std::regex::icase);
        // SE01.02 / SE01-02（季+集同时给出）
        static const std::regex kEpSeasonEp(R"(\bse\s*0*(\d{1,2})[\s._-]+0*(\d{1,3})\b)",
                                            std::regex::icase);
        std::smatch match;
        if(std::regex_search(stem, match, kEpCn)) {
            episode = std::atoi(match.str(1).c_str());
        } else if(std::regex_search(stem, match, kEpSxxEyy)) {
            if(season == 0)
                season = std::atoi(match.str(1).c_str());
            episode = std::atoi(match.str(2).c_str());
        } else if(std::regex_search(stem, match, kEpSeasonEp)) {
            if(season == 0)
                season = std::atoi(match.str(1).c_str());
            episode = std::atoi(match.str(2).c_str());
        } else if(std::regex_search(stem, match, kEpNxM)) {
            if(season == 0)
                season = std::atoi(match.str(1).c_str());
            episode = std::atoi(match.str(2).c_str());
        } else if(std::regex_search(stem, match, kEpWord)) {
            episode = std::atoi(match.str(1).c_str());
        }
        // 纯数字括号编号（[08] / 【11】）与父目录回显（剧名+N）
        if(episode == 0)
            episode = FindBracketEpisode(stem);
        if(episode == 0 && !parts.empty())
            episode = FindParentEchoEpisode(stem, parts.back());
    }

    if(episode > 0 || season > 0) {
        info.isEpisode = true;
        info.seriesName = DeriveSeriesName(stem, parts);
        info.seriesKey = SeriesKeyOf(info.seriesName);
        info.season = season > 0 ? season : 1;
        info.episode = episode;
        return info;
    }

    // ---- 电影 ----
    // 常见布局：<片名目录>/<文件>；同目录的特别篇用文件名副标题区分
    std::string titleRaw = parts.empty() ? stem : parts.front();
    if(parts.empty()) {
        // 只有以括号开头的多括号发行名才用 RootBracketTitle；
        // 书名号/普通片名的清洗交给 CleanVideoTitle（避免把 [国语] 当片名）
        const bool bracketStart = !stem.empty()
            && (stem[0] == '[' || stem[0] == '('
                || stem.compare(0, 3, "【") == 0 || stem.compare(0, 3, "（") == 0);
        info.title = bracketStart ? RootBracketTitle(stem) : std::string();
        if(info.title.empty())
            info.title = CleanVideoTitle(stem);
    } else {
        info.title = MovieVariantTitle(titleRaw, stem);
    }
    if(info.title.empty())
        info.title = CleanVideoTitle(titleRaw);
    if(info.title.empty())
        info.title = CleanVideoTitle(titleRaw);
    if(info.title.empty())
        info.title = Trim(titleRaw);
    const auto [pos, year] = FindYear(titleRaw);
    (void)pos;
    info.year = year;
    if(info.year == 0) {
        const auto fileYear = FindYear(stem);
        info.year = fileYear.second;
    }
    return info;
}

} // namespace linas
