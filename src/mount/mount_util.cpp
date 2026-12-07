#include "i_driver.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <vector>

#include "aliyun_driver.h"
#include "baidu_driver.h"
#include "google_driver.h"
#include "onedrive_driver.h"
#include "pan123_driver.h"
#include "quark_driver.h"
#include "pan115_driver.h"
#if defined(USE_SSH)
#include "sftp_driver.h"
#endif
#include "s3_driver.h"
#include "smb_driver.h"
#include "cJSON.h"
#include "crypto/md5.h"
#include "crypto/sha1.h"
#include "mount_sha256.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

constexpr size_t kHashChunk = 256 * 1024;

/** 分块读取文件并交给 sink；失败时返回 false 并写 error。 */
template <typename Sink>
bool StreamFile(const std::string& filePath, Sink&& sink, std::string& error) {
    std::ifstream in(filePath, std::ios::binary);
    if(!in) {
        error = "无法打开临时文件";
        return false;
    }
    std::vector<char> buf(kHashChunk);
    while(in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const size_t got = static_cast<size_t>(in.gcount());
        if(got == 0)
            break;
        sink(buf.data(), got);
    }
    if(in.bad()) {
        error = "读取临时文件失败";
        return false;
    }
    return true;
}

} // namespace

bool ReadFileRange(const std::string& filePath, uint64_t offset, uint64_t length,
                   std::string& out, std::string& error) {
    error.clear();
    out.clear();
    std::ifstream in(filePath, std::ios::binary);
    if(!in) {
        error = "无法打开临时文件";
        return false;
    }
    if(offset > 0)
        in.seekg(static_cast<std::streamoff>(offset));
    if(!in) {
        error = "定位临时文件失败";
        return false;
    }
    out.resize(static_cast<size_t>(length));
    in.read(&out[0], static_cast<std::streamsize>(length));
    out.resize(static_cast<size_t>(in.gcount()));
    if(in.bad()) {
        error = "读取临时文件失败";
        return false;
    }
    return true;
}

bool Sha256FileHex(const std::string& filePath, std::string& out,
                   std::string& error) {
    error.clear();
    Sha256Ctx ctx;
    const bool ok = StreamFile(filePath,
        [&ctx](const char* data, size_t len) { ctx.Update(data, len); }, error);
    if(!ok)
        return false;
    out = ctx.FinalHex();
    return true;
}

bool Sha1FileHexUpper(const std::string& filePath, std::string& out,
                      std::string& error) {
    error.clear();
    crypto::SHA1 sha;
    sha.Init();
    const bool ok = StreamFile(filePath,
        [&sha](const char* data, size_t len) {
            sha.Update(reinterpret_cast<const uint8_t*>(data), len);
        }, error);
    if(!ok)
        return false;
    sha.Finalize();
    uint8_t digest[20] = {0};
    sha.Result(digest);
    static const char* kHex = "0123456789ABCDEF";
    out.clear();
    out.reserve(40);
    for(uint8_t byte : digest) {
        out.push_back(kHex[byte >> 4]);
        out.push_back(kHex[byte & 0x0F]);
    }
    return true;
}

bool Md5FileHex(const std::string& filePath, std::string& out, std::string& error) {
    error.clear();
    crypto::MD5 md5;
    md5.Init();
    const bool ok = StreamFile(filePath,
        [&md5](const char* data, size_t len) {
            md5.Update(reinterpret_cast<const uint8_t*>(data),
                       static_cast<int>(len));
        }, error);
    if(!ok)
        return false;
    md5.Finalize();
    out = md5.HexDigest();
    return true;
}

void IMountDriver::WriteFile(const std::string& path, const std::string& filePath,
                             uint64_t size, OpCb cb) {
    std::ifstream in(filePath, std::ios::binary);
    if(!in) {
        cb(false, "无法打开临时文件");
        return;
    }
    std::string data;
    if(size > 0) {
        data.resize(static_cast<size_t>(size));
        in.read(&data[0], static_cast<std::streamsize>(size));
        data.resize(static_cast<size_t>(in.gcount()));
    }
    if(in.bad()) {
        cb(false, "读取临时文件失败");
        return;
    }
    Write(path, data, cb);
}

bool ParseDriverConfig(const std::string& json, std::map<std::string, std::string>& out,
                       std::string& error) {
    out.clear();
    error.clear();
    if(json.empty())
        return true;
    cJSON* root = cJSON_Parse(json.c_str());
    if(root == nullptr) {
        error = "配置不是合法 JSON";
        return false;
    }
    if(!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        error = "配置必须是 JSON 对象";
        return false;
    }
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, root) {
        const char* key = item->string;
        if(key == nullptr)
            continue;
        std::string value;
        if(cJSON_IsString(item))
            value = item->valuestring ? item->valuestring : "";
        else if(cJSON_IsNumber(item))
            value = std::to_string(static_cast<long long>(item->valuedouble));
        else if(cJSON_IsBool(item))
            value = cJSON_IsTrue(item) ? "true" : "false";
        out[key] = value;
    }
    cJSON_Delete(root);
    return true;
}

std::string DriverConfigValue(const std::map<std::string, std::string>& cfg,
                              const std::string& key, const std::string& def) {
    auto it = cfg.find(key);
    return it == cfg.end() ? def : it->second;
}

std::shared_ptr<IMountDriver> CreateMountDriver(const std::string& driver,
                                                const std::string& config,
                                                uvNetPlus::CNet* net,
                                                std::string& error) {
    error.clear();
    if(driver == "aliyun")
        return CAliyunDrive::Create(config, net, error);
    if(driver == "onedrive")
        return COneDriveDriver::Create(config, net, error);
    if(driver == "google")
        return CGoogleDriveDriver::Create(config, net, error);
    if(driver == "baidu")
        return CBaiduPanDriver::Create(config, net, error);
#if defined(USE_SSH)
    if(driver == "sftp")
        return CSftpMountDriver::Create(config, net, error);
#endif
    if(driver == "smb")
        return CSmbMountDriver::Create(config, net, error);
    if(driver == "s3")
        return CS3MountDriver::Create(config, net, error);
    if(driver == "123pan")
        return CPan123Driver::Create(config, net, error);
    if(driver == "quark")
        return CQuarkDriver::Create(config, net, error);
    if(driver == "115")
        return CPan115Driver::Create(config, net, error);
    error = "不支持的驱动: " + driver;
    return nullptr;
}

std::string NormalizeDriverPath(const std::string& path) {
    std::vector<std::string> parts;
    std::string cur;
    auto flush = [&]() {
        if(cur.empty() || cur == ".")
            return true;
        if(cur == "..") {
            if(parts.empty())
                return false;      // 越界
            parts.pop_back();
            return true;
        }
        parts.push_back(cur);
        return true;
    };
    for(char c : path) {
        if(c == '/' || c == '\\') {
            if(!flush())
                return std::string();
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if(!flush())
        return std::string();
    std::string out;
    for(const auto& part : parts)
        out += "/" + part;
    return out.empty() ? std::string("/") : out;
}

} // namespace linas
