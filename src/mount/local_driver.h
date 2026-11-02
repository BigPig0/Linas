#pragma once

#include "i_driver.h"

namespace linas {

/** 本地目录驱动：root 为服务器上的绝对目录。 */
class CLocalMountDriver : public IMountDriver {
public:
    explicit CLocalMountDriver(const std::string& root);
    ~CLocalMountDriver() override = default;

    void List(const std::string& path, ListCb cb) override;
    void Stat(const std::string& path, StatCb cb) override;
    void ReadRange(const std::string& path, uint64_t offset, uint64_t length,
                   DataCb cb) override;
    void Write(const std::string& path, const std::string& data, OpCb cb) override;
    void WriteFile(const std::string& path, const std::string& filePath,
                   uint64_t size, OpCb cb) override;
    bool ReadToFile(const std::string& path, const std::string& filePath,
                    ProgressCb progress, OpCb cb) override;
    bool SupportsFileWrite() const override { return true; }
    void Mkdir(const std::string& path, OpCb cb) override;
    void Remove(const std::string& path, OpCb cb) override;
    void Rename(const std::string& from, const std::string& to, OpCb cb) override;

private:
    /** 驱动路径 → 真实路径（越界/非法返回空） */
    std::string FsPath(const std::string& path) const;

    std::string m_root;   // 规范化后的绝对路径
};

} // namespace linas
