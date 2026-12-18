#include "media_scanner.h"

#include <cstring>

#include "file_signature.h"
#include "exif_parser.h"
#include "thumbnail.h"
#include "log.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

namespace linas {

// 同时进行的目录扫描请求上限，避免超大目录树一次性打开过多句柄。
static const size_t kMaxInflight = 32;

struct CMediaScanner::State {
    CMediaScanner* self = nullptr;
    std::deque<std::string> dirs;
    FileCallback onFile;
    DoneCallback onDone;
    size_t pending = 0;
};

struct CMediaScanner::Probe {
    State* state = nullptr;
    std::string path;
    uv_fs_t openReq{};
    uv_fs_t readReq{};
    uv_fs_t closeReq{};
    std::string buffer;
    int nread = 0;
    uv_file fd = -1;
    uint64_t size = 0;
    int64_t mtime = 0;
};

CMediaScanner::CMediaScanner(uv_loop_t* loop) : m_loop(loop) {}

CMediaScanner::~CMediaScanner() {
    // 扫描尚未结束即销毁时，直接丢弃状态（调用方需确保事件循环随后不再运行）。
    delete m_state;
    m_state = nullptr;
}

void CMediaScanner::Scan(const std::string& root, FileCallback onFile, DoneCallback onDone) {
    if(m_state != nullptr) {
        LINAS_WARN("上一次扫描尚未结束，忽略本次扫描请求: %s", root.c_str());
        return;
    }

    State* state = new State();
    state->self = this;
    state->onFile = std::move(onFile);
    state->onDone = std::move(onDone);
    state->dirs.push_back(root);
    m_state = state;
    LINAS_INFO("开始扫描媒体目录: %s", root.c_str());
    ProcessNext(state);
}

void CMediaScanner::ProcessNext(State* state) {
    while(!state->dirs.empty() && state->pending < kMaxInflight) {
        std::string dir = state->dirs.front();
        state->dirs.pop_front();

        uv_fs_t* req = new uv_fs_t();
        req->data = state;
        state->pending++;
        uv_fs_scandir(m_loop, req, dir.c_str(), 0, OnScanDir);
    }

    if(state->dirs.empty() && state->pending == 0)
        Finish(state);
}

void CMediaScanner::OnScanDir(uv_fs_t* req) {
    State* state = static_cast<State*>(req->data);
    if(req->result >= 0) {
        std::string dir = req->path ? req->path : "";
        while(!dir.empty() && (dir.back() == '/' || dir.back() == '\\'))
            dir.pop_back();

        uv_dirent_t entry;
        while(uv_fs_scandir_next(req, &entry) != UV_EOF) {
            if(std::strcmp(entry.name, ".") == 0 || std::strcmp(entry.name, "..") == 0)
                continue;

            std::string path = dir + "/" + entry.name;
            if(entry.type == UV_DIRENT_DIR) {
                // 跳过隐藏目录（.linas-trash 回收站等）
                if(entry.name[0] == '.')
                    continue;
                state->dirs.push_back(path);
            }
            else if(entry.type == UV_DIRENT_FILE || entry.type == UV_DIRENT_LINK) {
                // 跳过点文件：.linas-trash / .linas-backup-index / 上传中的 .linas-part-*
                if(entry.name[0] == '.')
                    continue;
                state->self->ProbeHeader(state, path);
            }
        }
    } else {
        LINAS_WARN("扫描目录失败: %s (%s)", req->path ? req->path : "",
                   uv_strerror(static_cast<int>(req->result)));
    }

    uv_fs_req_cleanup(req);
    delete req;
    state->pending--;
    state->self->ProcessNext(state);
}

bool CMediaScanner::ProbeOne(const std::string& path, FileCallback onFile,
                             DoneCallback onDone) {
    if(m_state != nullptr)
        return false;                        // 整目录扫描进行中：调用方稍后重试
    State* state = new State();
    state->self = this;
    state->onFile = std::move(onFile);
    state->onDone = std::move(onDone);
    m_state = state;
    ProbeHeader(state, path);
    return true;
}

void CMediaScanner::ProbeHeader(State* state, const std::string& path) {
    Probe* probe = new Probe();
    probe->state = state;
    probe->path = path;
    state->pending++;

    probe->openReq.data = probe;
    uv_fs_open(m_loop, &probe->openReq, path.c_str(), O_RDONLY | O_BINARY, 0, OnOpen);
}

void CMediaScanner::OnOpen(uv_fs_t* req) {
    Probe* probe = static_cast<Probe*>(req->data);
    if(req->result < 0) {
        probe->state->pending--;
        probe->state->self->ProcessNext(probe->state);
        uv_fs_req_cleanup(&probe->openReq);
        delete probe;
        return;
    }

    probe->fd = req->result;
    uv_loop_t* loop = probe->state->self->m_loop;

    uv_fs_t statReq;
    if(uv_fs_fstat(loop, &statReq, probe->fd, nullptr) == 0) {
        probe->size = statReq.statbuf.st_size;
#if defined(_WIN32)
        // libuv 在 Windows 也统一暴露 st_mtim（不再有 st_mtime 宏）
        probe->mtime = static_cast<int64_t>(statReq.statbuf.st_mtim.tv_sec);
#else
        probe->mtime = static_cast<int64_t>(statReq.statbuf.st_mtime);
#endif
    }
    uv_fs_req_cleanup(&statReq);

    probe->buffer.resize(CFileSignature::kProbeSize);
    uv_buf_t iov = uv_buf_init(probe->buffer.data(), CFileSignature::kProbeSize);
    probe->readReq.data = probe;
    uv_fs_read(loop, &probe->readReq, probe->fd, &iov, 1, 0, OnRead);
}

void CMediaScanner::OnRead(uv_fs_t* req) {
    Probe* probe = static_cast<Probe*>(req->data);
    probe->nread = req->result >= 0 ? static_cast<int>(req->result) : 0;

    probe->closeReq.data = probe;
    uv_fs_close(probe->state->self->m_loop, &probe->closeReq, probe->fd, OnClose);
}

void CMediaScanner::OnClose(uv_fs_t* req) {
    Probe* probe = static_cast<Probe*>(req->data);
    State* state = probe->state;

    state->self->EmitProbed(probe);

    uv_fs_req_cleanup(&probe->openReq);
    uv_fs_req_cleanup(&probe->readReq);
    uv_fs_req_cleanup(&probe->closeReq);
    delete probe;

    state->pending--;
    state->self->ProcessNext(state);
}

void CMediaScanner::EmitProbed(Probe* probe) {
    if(probe->nread <= 0)
        return;

    MediaKind kind = MediaKind::Unknown;
    std::string format = CFileSignature::Detect(probe->buffer.data(), probe->nread, kind);
    if(format.empty())
        return;

    MediaFile file;
    file.path = probe->path;
    size_t slash = probe->path.find_last_of("/\\");
    file.name = slash == std::string::npos ? probe->path : probe->path.substr(slash + 1);
    file.format = format;
    file.kind = kind;
    file.size = probe->size;
    file.mtime = probe->mtime;

    int orientation = 0;
    if(format == "jpg" || format == "tif") {
        CExifParser::Info info;
        if(CExifParser::Parse(probe->buffer.data(), probe->nread, info)) {
            file.taken = info.taken;
            file.latitude = info.latitude;
            file.longitude = info.longitude;
            orientation = info.orientation;
        }
    }
    if(kind == MediaKind::Image) {
        // 尺寸入库（灯箱首帧按铺满比例显示用）；SOF 超出探测缓冲时留给增量回填补齐。
        // 预览生成用了 -auto-orient，尺寸按 EXIF 方向校正（旋转 90/270 宽高互换）
        CThumbnailer::ProbeImageSizeFromBuffer(
            reinterpret_cast<const unsigned char*>(probe->buffer.data()),
            static_cast<size_t>(probe->nread), file.width, file.height);
        if(orientation >= 5 && orientation <= 8 && file.width > 0 && file.height > 0) {
            std::swap(file.width, file.height);
            file.rotated = true;
        }
    }

    if(probe->state->onFile)
        probe->state->onFile(file);
}

void CMediaScanner::Finish(State* state) {
    DoneCallback done = state->onDone;
    m_state = nullptr;
    delete state;
    LINAS_INFO("媒体目录扫描完成");
    if(done)
        done();
}

} // namespace linas
