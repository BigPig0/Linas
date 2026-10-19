#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace uvNetPlus {
namespace Http {
class CHttpResponse;
}
} // namespace uvNetPlus

namespace linas {

class CApplication;

/**
 * 流式 ZIP 打包（不落盘、不整体载入内存）。
 *
 * 采用 STORE（不压缩）以换取速度；每个文件用 data descriptor 承载 CRC/大小，
 * 因此可以边读边写，不需要预先扫描内容。通过 Scheduler 分片推进，
 * 单次 tick 最多写 ~256KB 且受发送队列积压约束，不阻塞事件循环。
 *
 * 用法：
 *   CZipStream zip(app, response, "download.zip");
 *   zip.AddFile("/abs/path", "rel/name");       // 可多次
 *   zip.Start();                                 // 开始异步输出
 */
class CZipStream : public std::enable_shared_from_this<CZipStream> {
public:
    CZipStream(CApplication& app, uvNetPlus::Http::CHttpResponse& response,
               std::string archiveName);
    ~CZipStream();

    /** 添加一个文件（fsPath 绝对路径；nameInZip 为归档内路径） */
    bool AddFile(const std::string& fsPath, const std::string& nameInZip);
    /** 文件数 */
    size_t Count() const { return m_entries.size(); }

    /** 开始输出（异步；结束时自行 res.End()） */
    void Start();

private:
    struct Entry {
        std::string fsPath;
        std::string name;
        uint64_t    size = 0;
        int64_t     mtime = 0;
        uint32_t    crc = 0;
        uint64_t    offset = 0;      // 本地文件头在归档中的偏移
    };

    void Tick();
    void Abort();

    CApplication*                    m_app = nullptr;
    uvNetPlus::Http::CHttpResponse*  m_res = nullptr;
    std::string                      m_name;
    std::vector<Entry>               m_entries;
    std::vector<char>                m_buffer;
    size_t                           m_index = 0;
    uint64_t                         m_fileOffset = 0;
    bool                             m_headerWritten = false;
    bool                             m_finished = false;
    bool                             m_aborted = false;
    uint64_t                         m_timer = 0;
    uint64_t                         m_bytesOut = 0;
    uint64_t                         m_centralOffset = 0;
};

} // namespace linas
