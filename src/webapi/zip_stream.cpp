#include "zip_stream.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>

#include <zlib.h>

#include "application.h"
#include "api_server_util.h"
#include "i_http.h"
#include "log.h"
#include "scheduler.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

constexpr size_t kChunk = 256 * 1024;
constexpr size_t kHighWater = 2 * 1024 * 1024;

void Put16(std::string& out, uint16_t value) {
    out.push_back(static_cast<char>(value & 0xFF));
    out.push_back(static_cast<char>((value >> 8) & 0xFF));
}

void Put32(std::string& out, uint32_t value) {
    for(int i = 0; i < 4; ++i)
        out.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
}

/** unix 秒 → DOS 时间/日期 */
void DosTime(int64_t unixSec, uint16_t& dosTime, uint16_t& dosDate) {
    const std::time_t t = static_cast<std::time_t>(unixSec > 0 ? unixSec : std::time(nullptr));
    std::tm tm{};
    localtime_r(&t, &tm);
    dosTime = static_cast<uint16_t>((tm.tm_hour << 11) | (tm.tm_min << 5) | (tm.tm_sec / 2));
    dosDate = static_cast<uint16_t>(((tm.tm_year - 80) << 9) | ((tm.tm_mon + 1) << 5)
                                    | tm.tm_mday);
}

std::string LocalHeader(const std::string& name, int64_t mtime) {
    uint16_t dosTime = 0, dosDate = 0;
    DosTime(mtime, dosTime, dosDate);
    std::string head;
    Put32(head, 0x04034b50);
    Put16(head, 20);                      // version needed
    Put16(head, 0x0008);                  // flags: 使用 data descriptor
    Put16(head, 0);                       // method: store
    Put16(head, dosTime);
    Put16(head, dosDate);
    Put32(head, 0);                       // crc（descriptor 给出）
    Put32(head, 0);                       // comp size
    Put32(head, 0);                       // uncomp size
    Put16(head, static_cast<uint16_t>(name.size()));
    Put16(head, 0);                       // extra len
    head += name;
    return head;
}

std::string DataDescriptor(uint32_t crc, uint64_t size) {
    std::string out;
    Put32(out, 0x08074b50);
    Put32(out, crc);
    Put32(out, static_cast<uint32_t>(size));
    Put32(out, static_cast<uint32_t>(size));
    return out;
}

} // namespace

CZipStream::CZipStream(CApplication& app, uvNetPlus::Http::CHttpResponse& response,
                       std::string archiveName)
    : m_app(&app), m_res(&response), m_name(std::move(archiveName)) {
    m_buffer.resize(kChunk);
    m_res->async = true;
    m_res->chunked = true;                // 未知总长度：分块传输
    m_res->statusCode = 200;
    // 注意：写头时必须显式声明 chunked（WriteHead 是原始头，不经过 SetHeader 的自动补全）
    m_res->WriteHead(200, "", "Content-Type: application/zip\r\n"
                              "Transfer-Encoding: chunked\r\n"
                              "Content-Disposition: attachment; filename=\"" + m_name
                              + "\"\r\n" + SecurityHeaders());
    std::weak_ptr<CZipStream> weak = weak_from_this();
    m_res->OnClose = [weak](uvNetPlus::Http::CHttpResponse&) {
        if(auto self = weak.lock()) {
            self->m_aborted = true;
            if(self->m_timer != 0) {
                self->m_app->Scheduler().Cancel(self->m_timer);
                self->m_timer = 0;
            }
        }
    };
}

CZipStream::~CZipStream() {
    if(m_timer != 0 && m_app != nullptr) {
        m_app->Scheduler().Cancel(m_timer);
        m_timer = 0;
    }
}

bool CZipStream::AddFile(const std::string& fsPath, const std::string& nameInZip) {
    std::error_code ec;
    if(!fs::is_regular_file(fsPath, ec))
        return false;
    Entry entry;
    entry.fsPath = fsPath;
    entry.name = nameInZip;
    entry.size = static_cast<uint64_t>(fs::file_size(fsPath, ec));
    const auto ft = fs::last_write_time(fsPath, ec);
    if(!ec) {
        const auto sys = std::chrono::system_clock::now()
                         + (ft - fs::file_time_type::clock::now());
        entry.mtime = std::chrono::system_clock::to_time_t(sys);
    }
    m_entries.push_back(std::move(entry));
    return true;
}

void CZipStream::Start() {
    // 预先计算每个条目的本地头偏移（名称与大小已确定）
    uint64_t offset = 0;
    for(auto& entry : m_entries) {
        entry.offset = offset;
        offset += LocalHeader(entry.name, entry.mtime).size() + entry.size
                  + DataDescriptor(0, entry.size).size();
    }
    m_centralOffset = offset;
    auto self = shared_from_this();
    m_timer = m_app->Scheduler().Every(1, [self]() { self->Tick(); });
    Tick();
}

void CZipStream::Tick() {
    if(m_aborted || m_finished || m_res == nullptr) {
        if(m_timer != 0) {
            m_app->Scheduler().Cancel(m_timer);
            m_timer = 0;
        }
        return;
    }
    auto& res = *m_res;

    for(;;) {
        if(res.PendingBytes() >= kHighWater)
            return;                        // 背压：下次 tick 继续

        if(m_index >= m_entries.size()) {
            // 中央目录 + EOCD（一次性写入：条目数通常在可接受范围内）
            std::string central;
            for(const auto& entry : m_entries) {
                uint16_t dosTime = 0, dosDate = 0;
                DosTime(entry.mtime, dosTime, dosDate);
                Put32(central, 0x02014b50);
                Put16(central, 20);        // version made by
                Put16(central, 20);        // version needed
                Put16(central, 0x0008);    // flags
                Put16(central, 0);         // method
                Put16(central, dosTime);
                Put16(central, dosDate);
                Put32(central, entry.crc);
                Put32(central, static_cast<uint32_t>(entry.size));
                Put32(central, static_cast<uint32_t>(entry.size));
                Put16(central, static_cast<uint16_t>(entry.name.size()));
                Put16(central, 0);         // extra
                Put16(central, 0);         // comment
                Put16(central, 0);         // disk
                Put16(central, 0);         // internal attrs
                Put32(central, 0);         // external attrs
                Put32(central, static_cast<uint32_t>(entry.offset));
                central += entry.name;
            }
            std::string tail;
            Put32(tail, 0x06054b50);
            Put16(tail, 0);
            Put16(tail, 0);
            Put16(tail, static_cast<uint16_t>(m_entries.size()));
            Put16(tail, static_cast<uint16_t>(m_entries.size()));
            Put32(tail, static_cast<uint32_t>(central.size()));
            Put32(tail, static_cast<uint32_t>(m_centralOffset));
            Put16(tail, 0);
            res.Write(central);
            res.Write(tail);
            res.End();
            m_finished = true;
            if(m_timer != 0) {
                m_app->Scheduler().Cancel(m_timer);
                m_timer = 0;
            }
            return;
        }

        Entry& entry = m_entries[m_index];
        if(!m_headerWritten) {
            res.Write(LocalHeader(entry.name, entry.mtime));
            m_headerWritten = true;
            m_fileOffset = 0;
        }

        std::ifstream in(entry.fsPath, std::ios::binary);
        if(!in.is_open()) {
            LINAS_WARN("ZIP: 无法读取 %s（跳过内容）", entry.fsPath.c_str());
            entry.size = 0;
            m_fileOffset = entry.size;
        } else {
            in.seekg(static_cast<std::streamoff>(m_fileOffset), std::ios::beg);
            in.read(m_buffer.data(), static_cast<std::streamsize>(kChunk));
            const std::streamsize got = in.gcount();
            if(got > 0) {
                res.Write(std::string_view(m_buffer.data(), static_cast<size_t>(got)));
                entry.crc = static_cast<uint32_t>(
                    crc32(entry.crc, reinterpret_cast<const Bytef*>(m_buffer.data()),
                          static_cast<uInt>(got)));
                m_fileOffset += static_cast<uint64_t>(got);
                if(m_fileOffset < entry.size)
                    return;                // 还有剩余：下次 tick 继续
            }
        }

        res.Write(DataDescriptor(entry.crc, entry.size));
        m_index++;
        m_headerWritten = false;
        m_fileOffset = 0;
    }
}

} // namespace linas
