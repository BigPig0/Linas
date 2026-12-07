#include "ntlm_source.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace linas {

namespace {

std::string Trim(const std::string& text) {
    size_t b = 0, e = text.size();
    while(b < e && (text[b] == ' ' || text[b] == '\t' || text[b] == '\r'))
        ++b;
    while(e > b && (text[e - 1] == ' ' || text[e - 1] == '\t' || text[e - 1] == '\r'))
        --e;
    return text.substr(b, e - b);
}

int HexValue(char c) {
    if(c >= '0' && c <= '9')
        return c - '0';
    if(c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if(c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/** 32 位十六进制 → 16 字节；非法返回空。 */
std::string DecodeHex16(const std::string& hex) {
    if(hex.size() != 32)
        return {};
    std::string out;
    out.reserve(16);
    for(size_t i = 0; i < 32; i += 2) {
        const int hi = HexValue(hex[i]);
        const int lo = HexValue(hex[i + 1]);
        if(hi < 0 || lo < 0)
            return {};
        out.push_back(static_cast<char>((hi << 4) | lo));
    }
    return out;
}

#if !defined(_WIN32)
bool RunCapture(const std::vector<std::string>& args, std::string& output, int& exitCode) {
    output.clear();
    exitCode = -1;
    if(args.empty())
        return false;

    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for(const auto& arg : args)
        argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);

    int pipeFd[2];
    if(::pipe(pipeFd) != 0)
        return false;

    const pid_t pid = ::fork();
    if(pid < 0) {
        ::close(pipeFd[0]);
        ::close(pipeFd[1]);
        return false;
    }
    if(pid == 0) {
        ::close(pipeFd[0]);
        ::dup2(pipeFd[1], STDOUT_FILENO);
        ::dup2(pipeFd[1], STDERR_FILENO);
        ::close(pipeFd[1]);
        ::execvp(argv[0], argv.data());
        _exit(127);
    }

    ::close(pipeFd[1]);
    char buffer[4096];
    while(true) {
        const ssize_t n = ::read(pipeFd[0], buffer, sizeof(buffer));
        if(n > 0) {
            if(output.size() < 1024 * 1024)
                output.append(buffer, static_cast<size_t>(n));
            continue;
        }
        if(n == 0)
            break;
        if(errno == EINTR)
            continue;
        break;
    }
    ::close(pipeFd[0]);

    int status = 0;
    while(::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if(WIFEXITED(status))
        exitCode = WEXITSTATUS(status);
    else if(WIFSIGNALED(status))
        exitCode = 128 + WTERMSIG(status);
    return true;
}
#endif // !_WIN32

} // namespace

std::map<std::string, std::string> ParsePdbeditDump(const std::string& text) {
    std::map<std::string, std::string> out;
    size_t start = 0;
    while(start <= text.size()) {
        const size_t end = text.find('\n', start);
        const std::string line = Trim(text.substr(
            start, end == std::string::npos ? std::string::npos : end - start));
        start = (end == std::string::npos) ? text.size() + 1 : end + 1;
        if(line.empty())
            continue;

        // 按 ':' 切分（口令哈希字段不会包含 ':'）
        std::vector<std::string> fields;
        size_t fieldStart = 0;
        while(true) {
            const size_t colon = line.find(':', fieldStart);
            if(colon == std::string::npos) {
                fields.push_back(line.substr(fieldStart));
                break;
            }
            fields.push_back(line.substr(fieldStart, colon - fieldStart));
            fieldStart = colon + 1;
        }
        if(fields.size() < 4)
            continue;
        const std::string& user = fields[0];
        if(user.empty())
            continue;
        std::string hash = DecodeHex16(fields[3]);
        if(hash.size() != 16)
            continue;                       // NO PASSWORD / 禁用账号
        out[user] = std::move(hash);
    }
    return out;
}

bool LoadSambaNtHashes(const std::string& pdbeditBin,
                       std::map<std::string, std::string>& out, std::string& error) {
    error.clear();
    out.clear();
#if defined(_WIN32)
    (void)pdbeditBin;
    error = "Windows 不支持从 Samba passdb 导入账号";
    return false;
#else
    const std::string bin = pdbeditBin.empty() ? "pdbedit" : pdbeditBin;
    std::string output;
    int exitCode = -1;
    if(!RunCapture({bin, "-L", "-w"}, output, exitCode)) {
        error = "无法执行 " + bin;
        return false;
    }
    if(exitCode == 127) {
        error = bin + " 不可用（未安装 samba-common-bin？）";
        return false;
    }
    if(exitCode != 0) {
        error = bin + " 执行失败（exit=" + std::to_string(exitCode) + "，需要 root）";
        return false;
    }
    out = ParsePdbeditDump(output);
    return true;
#endif
}

} // namespace linas
