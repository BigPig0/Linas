#include "i_driver.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>

#include "aliyun_driver.h"
#include "baidu_driver.h"
#include "google_driver.h"
#include "onedrive_driver.h"
#include "pan123_driver.h"
#include "quark_driver.h"
#include "pan115_driver.h"
#include "sftp_driver.h"
#include "s3_driver.h"
#include "smb_driver.h"
#include "cJSON.h"

namespace fs = std::filesystem;

namespace linas {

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
    if(driver == "sftp")
        return CSftpMountDriver::Create(config, net, error);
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
