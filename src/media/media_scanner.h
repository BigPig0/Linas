#pragma once

#include <deque>
#include <functional>
#include <string>

#include "uv.h"

#include "media_types.h"

namespace linas {

/**
 * 基于 libuv 的异步媒体目录扫描器。
 *
 * 递归遍历目录，读取每个文件的文件头识别媒体格式，并对图片解析 EXIF。
 * 所有 IO 均为异步，不阻塞事件循环；同一实例同一时间只允许一次扫描。
 */
class CMediaScanner {
public:
    using FileCallback = std::function<void(const MediaFile&)>;
    using DoneCallback = std::function<void()>;

    explicit CMediaScanner(uv_loop_t* loop);
    ~CMediaScanner();

    CMediaScanner(const CMediaScanner&) = delete;
    CMediaScanner& operator=(const CMediaScanner&) = delete;

    /** 递归扫描 root；扫描期间重复调用将被忽略。 */
    void Scan(const std::string& root, FileCallback onFile, DoneCallback onDone);

    /**
     * 只探测一个文件（上传完成后立即入库用）。
     * 扫描器正忙（整目录扫描进行中）时返回 false，调用方应稍后重试。
     */
    bool ProbeOne(const std::string& path, FileCallback onFile, DoneCallback onDone);
    bool Busy() const { return m_state != nullptr; }

private:
    struct State;
    struct Probe;

    void ProcessNext(State* state);
    void ProbeHeader(State* state, const std::string& path);
    void EmitProbed(Probe* probe);
    void Finish(State* state);

    static void OnScanDir(uv_fs_t* req);
    static void OnOpen(uv_fs_t* req);
    static void OnRead(uv_fs_t* req);
    static void OnClose(uv_fs_t* req);

    uv_loop_t* m_loop = nullptr;
    State* m_state = nullptr;
};

} // namespace linas
