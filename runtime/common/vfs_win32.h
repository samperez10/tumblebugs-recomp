#ifndef TUMBLEBUGS_VFS_WIN32_H
#define TUMBLEBUGS_VFS_WIN32_H

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(__ANDROID__) && defined(TB_ANDROID_APP)
#include <android/asset_manager.h>
#endif

namespace tb {

struct VfsFile {
    bool isAssetFd = false;
    int fd = -1;
    int64_t assetStart = 0;
    int64_t assetLen = 0;
    int64_t pos = 0;
    bool writable = false;
    std::string relPath;
};

class VfsWin32 {
public:
    bool init(const std::string& assetDir, const std::string& saveDir);

#if defined(__ANDROID__) && defined(TB_ANDROID_APP)
    bool initAndroid(AAssetManager* mgr, const std::string& assetSubdir, const std::string& saveDir);
#endif

    const std::string& assetDir() const { return assetDir_; }
    const std::string& saveDir() const { return saveDir_; }

    std::string normalizeRelPath(const std::string& winPath) const;
    bool readAllBytes(const std::string& winPath, std::vector<uint8_t>& out);

    uint32_t openFile(const std::string& winPath, uint32_t desiredAccess, uint32_t creationDisposition);
    bool closeFile(uint32_t handle);
    bool readFile(uint32_t handle, void* buf, uint32_t toRead, uint32_t& outRead);
    bool writeFile(uint32_t handle, const void* buf, uint32_t toWrite, uint32_t& outWritten);
    int64_t seekFile(uint32_t handle, int64_t offset, uint32_t moveMethod);
    int64_t fileSize(uint32_t handle);
    bool setEndOfFile(uint32_t handle);
    bool getFileMmapInfo(uint32_t handle, int& outFd, int64_t& outBaseOffset, int64_t& outLen) const;
    bool flushFile(uint32_t handle);
    void flushAllWritable();
    bool deleteFile(const std::string& winPath);
    bool moveFile(const std::string& srcWinPath, const std::string& dstWinPath);
    bool fileExists(const std::string& winPath);
    bool createDirectory(const std::string& winPath);

    std::vector<std::string> findMatching(const std::string& winPattern);

    std::string resolveWritePath(const std::string& winPath) const;
    std::string resolveReadHostPath(const std::string& winPath) const;

private:
    std::string findCaseInsensitiveInDir(const std::string& rootDir, const std::string& relPath) const;
    void ensureParentDirs(const std::string& fullPath) const;

    std::string assetDir_;
    std::string saveDir_;

#if defined(__ANDROID__) && defined(TB_ANDROID_APP)
    AAssetManager* assetMgr_ = nullptr;
    std::string assetSubdir_;
    std::unordered_map<std::string, std::string> androidAssetIndex_;
    void indexAndroidAssetsLocked(const std::string& relSubdir);
#endif

    mutable std::mutex mu_;
    uint32_t nextHandle_ = 0x100u;
    std::unordered_map<uint32_t, VfsFile> handles_;
};

VfsWin32& vfs();

}  // namespace tb

#endif  // TUMBLEBUGS_VFS_WIN32_H
