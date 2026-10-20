#pragma once

#include <cstdint>
#include <string>

namespace linas {

/**
 * 影视库路径解析（纯逻辑，可单测）。
 *
 * 目标：不依赖在线刮削，从目录/文件名里尽可能准确地取出
 * 「电影：片名 + 年份」「剧集：剧名 + 季 + 集」。
 *
 * 支持两类常见命名：
 *   - 电影：`白蛇：缘起.BD.1080p.国语中英双字.mkv`
 *           `[阿丽塔：战斗天使].Alita.Battle.Angel.2019.UHD.BluRay...`
 *           `变相怪杰2：面具之子.特效中英字幕.Son.of.The.Mask.2005.BD1080P...`
 *   - 剧集：`生活大爆炸/第1季/生活大爆炸第1季第10集.mkv`
 *           `Show/Season 01/S01E02.mkv`、`Show/Show - 1x02.mkv`
 */
struct VideoInfo {
    bool        isEpisode = false;
    std::string title;          // 电影片名（剧集留空，用 SxxExx 显示）
    std::string seriesName;     // 剧名
    std::string seriesKey;      // 剧名归一化键（小写、空白折叠，用于聚合）
    int         year = 0;       // 0 = 未知
    int         season = 0;     // 0 = 未知
    int         episode = 0;    // 0 = 未知
};

/**
 * 解析一个视频文件（fsPath 必须位于 root 之下）。
 * @param root   影视库根目录（用于判断"第一层目录=剧名/片名目录"）
 * @param fsPath 视频文件的绝对路径
 */
VideoInfo ParseVideoPath(const std::string& root, const std::string& fsPath);

/** 从一段名字里清洗出片名（去发布组/分辨率/编码/语言标记，处理括号中文名） */
std::string CleanVideoTitle(const std::string& raw);

/** 音频：从目录/文件名解析（Artist/Album/NN - Title.ext；也支持 "Artist - Title.ext"） */
struct AudioInfo {
    std::string artist;
    std::string album;
    std::string title;
    int         trackNo = 0;
};
AudioInfo ParseAudioPath(const std::string& root, const std::string& fsPath);

/** 是否是音乐库会收录的扩展名（小写，含点） */
bool IsAudioExtension(const std::string& ext);

/** 剧名归一化键（小写、去掉首尾空白、空白折叠为单个空格） */
std::string SeriesKeyOf(const std::string& name);

/** 是否是影视库会收录的视频扩展名（小写，含点） */
bool IsVideoExtension(const std::string& ext);

} // namespace linas
