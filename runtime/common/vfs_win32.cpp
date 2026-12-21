#include "vfs_win32.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__ANDROID__) && defined(TB_ANDROID_APP)
#include <android/log.h>
#endif

namespace tb {

namespace {

std::string toLowerAscii(const std::string& s) {
    std::string r = s;
    for (char& c : r) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return r;
}

bool wildcardMatch(const char* pat, const char* str) {
    while (*pat) {
        if (*pat == '*') {
            while (*pat == '*') ++pat;
            if (!*pat) return true;
            while (*str) {
                if (wildcardMatch(pat, str)) return true;
                ++str;
            }
            return false;
        }
        if (*pat == '?' || std::tolower((unsigned char)*pat) == std::tolower((unsigned char)*str)) {
            if (!*str) return false;
            ++pat;
            ++str;
        } else {
            return false;
        }
    }
    return *str == '\0';
}

bool mkdirRecursive(const std::string& dir) {
    if (dir.empty()) return true;
    struct stat st {};
    if (stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return true;
    size_t pos = dir.find_last_of('/');
    if (pos != std::string::npos && pos > 0) {
        if (!mkdirRecursive(dir.substr(0, pos))) return false;
    }
    return mkdir(dir.c_str(), 0755) == 0 || errno == EEXIST;
}

}  // namespace

VfsWin32& vfs() {
    static VfsWin32 g;
    return g;
}

bool VfsWin32::init(const std::string& assetDir, const std::string& saveDir) {
    std::lock_guard<std::mutex> lk(mu_);
    assetDir_ = assetDir;
    saveDir_ = saveDir;
    while (!assetDir_.empty() && assetDir_.back() == '/') assetDir_.pop_back();
    while (!saveDir_.empty() && saveDir_.back() == '/') saveDir_.pop_back();
    if (!saveDir_.empty()) {
        if (!mkdirRecursive(saveDir_)) return false;
    }
    return true;
}

#if defined(__ANDROID__) && defined(TB_ANDROID_APP)
void VfsWin32::indexAndroidAssetsLocked(const std::string& relSubdir) {
    std::string dirPath = assetSubdir_.empty()
        ? relSubdir
        : (relSubdir.empty() ? assetSubdir_ : (assetSubdir_ + "/" + relSubdir));
    AAssetDir* dir = AAssetManager_openDir(assetMgr_, dirPath.c_str());
    if (!dir) return;
    while (const char* name = AAssetDir_getNextFileName(dir)) {
        std::string rel = relSubdir.empty() ? std::string(name) : (relSubdir + "/" + name);
        std::string full = assetSubdir_.empty() ? rel : (assetSubdir_ + "/" + rel);
        androidAssetIndex_[toLowerAscii(rel)] = full;
    }
    AAssetDir_close(dir);
}

bool VfsWin32::initAndroid(AAssetManager* mgr, const std::string& assetSubdir, const std::string& saveDir) {
    std::lock_guard<std::mutex> lk(mu_);
    assetMgr_ = mgr;
    assetSubdir_ = assetSubdir;
    while (!assetSubdir_.empty() && assetSubdir_.back() == '/') assetSubdir_.pop_back();
    saveDir_ = saveDir;
    while (!saveDir_.empty() && saveDir_.back() == '/') saveDir_.pop_back();
    if (!saveDir_.empty()) {
        if (!mkdirRecursive(saveDir_)) return false;
    }
    androidAssetIndex_.clear();
    if (assetMgr_) {
        indexAndroidAssetsLocked("");
        indexAndroidAssetsLocked("media");
        indexAndroidAssetsLocked("media/sfx");
        indexAndroidAssetsLocked("sfx");
        __android_log_print(ANDROID_LOG_INFO, "Tumblebugs",
                            "VfsWin32::initAndroid indexed %zu APK assets (subdir='%s')",
                            androidAssetIndex_.size(), assetSubdir_.c_str());
    }
    return true;
}
#endif

std::string VfsWin32::normalizeRelPath(const std::string& winPath) const {
    std::string p = winPath;
    for (char& c : p) {
        if (c == '\\') c = '/';
    }
    if (p.size() >= 2 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':') {
        p = p.substr(2);
    }
    static const char* kPrefixes[] = {"/game/", "game/", "/tumblebugs/", "tumblebugs/"};
    std::string low = toLowerAscii(p);
    for (const char* pref : kPrefixes) {
        size_t len = std::strlen(pref);
        if (low.rfind(pref, 0) == 0) {
            p = p.substr(len);
            low = toLowerAscii(p);
        }
    }

    std::vector<std::string> parts;
    size_t i = 0;
    while (i < p.size()) {
        while (i < p.size() && p[i] == '/') ++i;
        size_t j = i;
        while (j < p.size() && p[j] != '/') ++j;
        if (j > i) {
            std::string tok = p.substr(i, j - i);
            if (tok == ".") {
                // skip
            } else if (tok == "..") {
                if (!parts.empty()) parts.pop_back();
            } else {
                parts.push_back(tok);
            }
        }
        i = j;
    }

    std::string out;
    for (size_t k = 0; k < parts.size(); ++k) {
        if (k) out.push_back('/');
        out += parts[k];
    }
    return out;
}

std::string VfsWin32::findCaseInsensitiveInDir(const std::string& rootDir, const std::string& relPath) const {
    if (rootDir.empty() || relPath.empty()) return "";
    std::string direct = rootDir + "/" + relPath;
    struct stat st {};
    if (stat(direct.c_str(), &st) == 0) return direct;

    std::string cur = rootDir;
    size_t i = 0;
    while (i < relPath.size()) {
        size_t slash = relPath.find('/', i);
        std::string seg = (slash == std::string::npos) ? relPath.substr(i) : relPath.substr(i, slash - i);
        std::string segLow = toLowerAscii(seg);
        DIR* d = opendir(cur.c_str());
        if (!d) return "";
        std::string matched;
        while (struct dirent* ent = readdir(d)) {
            if (toLowerAscii(ent->d_name) == segLow) {
                matched = ent->d_name;
                break;
            }
        }
        closedir(d);
        if (matched.empty()) return "";
        cur += "/" + matched;
        if (slash == std::string::npos) break;
        i = slash + 1;
    }
    return cur;
}

void VfsWin32::ensureParentDirs(const std::string& fullPath) const {
    size_t pos = fullPath.find_last_of('/');
    if (pos != std::string::npos && pos > 0) {
        mkdirRecursive(fullPath.substr(0, pos));
    }
}

std::string VfsWin32::resolveWritePath(const std::string& winPath) const {
    std::string rel = normalizeRelPath(winPath);
    if (rel.empty() || saveDir_.empty()) return "";
    std::string existing = findCaseInsensitiveInDir(saveDir_, rel);
    if (!existing.empty()) return existing;
    std::string dst = saveDir_ + "/" + rel;
    ensureParentDirs(dst);
    return dst;
}

std::string VfsWin32::resolveReadHostPath(const std::string& winPath) const {
    std::string rel = normalizeRelPath(winPath);
    if (rel.empty()) return "";
    std::string p = findCaseInsensitiveInDir(saveDir_, rel);
    if (!p.empty()) return p;
    p = findCaseInsensitiveInDir(assetDir_, rel);
    if (!p.empty()) return p;
    // Wildfire engine sometimes opens media files relative to "media/" directly
    return findCaseInsensitiveInDir(assetDir_, "media/" + rel);
}

bool VfsWin32::readAllBytes(const std::string& winPath, std::vector<uint8_t>& out) {
    out.clear();
    uint32_t h = openFile(winPath, 0x80000000u, 3);
    if (h == 0xFFFFFFFFu) return false;
    int64_t sz = fileSize(h);
    if (sz < 0) { closeFile(h); return false; }
    out.resize(static_cast<size_t>(sz));
    uint32_t total = 0;
    while (total < out.size()) {
        uint32_t got = 0;
        if (!readFile(h, out.data() + total, static_cast<uint32_t>(out.size() - total), got) || got == 0) {
            break;
        }
        total += got;
    }
    closeFile(h);
    out.resize(total);
    return true;
}

uint32_t VfsWin32::openFile(const std::string& winPath, uint32_t desiredAccess, uint32_t creationDisposition) {
    std::string rel = normalizeRelPath(winPath);
    if (rel.empty()) return 0xFFFFFFFFu;

    const bool wantWrite = (desiredAccess & 0x40000000u) != 0 ||
                           creationDisposition == 1 ||
                           creationDisposition == 2 ||
                           creationDisposition == 4 ||
                           creationDisposition == 5;

    std::lock_guard<std::mutex> lk(mu_);

    if (wantWrite) {
        std::string hostPath = findCaseInsensitiveInDir(saveDir_, rel);
        if (hostPath.empty()) {
            hostPath = saveDir_ + "/" + rel;
            ensureParentDirs(hostPath);
        }
        int flags = O_RDWR;
        if (creationDisposition == 1) flags |= O_CREAT | O_EXCL;
        else if (creationDisposition == 2) flags |= O_CREAT | O_TRUNC;
        else if (creationDisposition == 4) flags |= O_CREAT;
        else if (creationDisposition == 5) flags |= O_TRUNC;

        struct stat st {};
        if ((creationDisposition == 3 || creationDisposition == 4) && stat(hostPath.c_str(), &st) != 0) {
            std::string roPath = findCaseInsensitiveInDir(assetDir_, rel);
            if (!roPath.empty()) {
                int sfd = ::open(roPath.c_str(), O_RDONLY);
                int dfd = ::open(hostPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (sfd >= 0 && dfd >= 0) {
                    char buf[65536];
                    ssize_t n;
                    while ((n = ::read(sfd, buf, sizeof(buf))) > 0) ::write(dfd, buf, static_cast<size_t>(n));
                }
                if (sfd >= 0) ::close(sfd);
                if (dfd >= 0) ::close(dfd);
            }
        }

        int fd = ::open(hostPath.c_str(), flags, 0644);
        if (fd < 0) return 0xFFFFFFFFu;
        uint32_t h = nextHandle_++;
        handles_[h] = VfsFile{false, fd, 0, 0, 0, true, rel};
        return h;
    }

    // Read-only lookup: 1) saveDir_, 2) assetDir_, 3) assetDir_/media/, 4) Android AAssetManager
    std::string hostPath = findCaseInsensitiveInDir(saveDir_, rel);
    if (hostPath.empty()) hostPath = findCaseInsensitiveInDir(assetDir_, rel);
    if (hostPath.empty()) hostPath = findCaseInsensitiveInDir(assetDir_, "media/" + rel);
    if (!hostPath.empty()) {
        int fd = ::open(hostPath.c_str(), O_RDONLY);
        if (fd < 0) return 0xFFFFFFFFu;
        uint32_t h = nextHandle_++;
        handles_[h] = VfsFile{false, fd, 0, 0, 0, false, rel};
        return h;
    }

#if defined(__ANDROID__) && defined(TB_ANDROID_APP)
    if (assetMgr_) {
        std::string low = toLowerAscii(rel);
        auto it = androidAssetIndex_.find(low);
        if (it == androidAssetIndex_.end()) {
            it = androidAssetIndex_.find("media/" + low);
        }
        std::string apkPath = (it != androidAssetIndex_.end())
            ? it->second
            : (assetSubdir_.empty() ? rel : (assetSubdir_ + "/" + rel));
        AAsset* asset = AAssetManager_open(assetMgr_, apkPath.c_str(), AASSET_MODE_RANDOM);
        if (!asset && rel.rfind("media/", 0) != 0) {
            std::string alt = assetSubdir_.empty() ? ("media/" + rel) : (assetSubdir_ + "/media/" + rel);
            asset = AAssetManager_open(assetMgr_, alt.c_str(), AASSET_MODE_RANDOM);
        }
        if (asset) {
            off_t start = 0, len = 0;
            int fd = AAsset_openFileDescriptor(asset, &start, &len);
            AAsset_close(asset);
            if (fd >= 0) {
                uint32_t h = nextHandle_++;
                handles_[h] = VfsFile{true, fd, static_cast<int64_t>(start), static_cast<int64_t>(len), 0, false, rel};
                return h;
            }
        }
    }
#endif

    return 0xFFFFFFFFu;
}

bool VfsWin32::closeFile(uint32_t handle) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = handles_.find(handle);
    if (it == handles_.end()) return false;
    if (it->second.fd >= 0) ::close(it->second.fd);
    handles_.erase(it);
    return true;
}

bool VfsWin32::readFile(uint32_t handle, void* buf, uint32_t toRead, uint32_t& outRead) {
    outRead = 0;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = handles_.find(handle);
    if (it == handles_.end()) return false;
    auto& f = it->second;
    if (f.isAssetFd) {
        int64_t avail = f.assetLen - f.pos;
        if (avail <= 0) return true;
        uint32_t n = static_cast<uint32_t>(std::min<int64_t>(toRead, avail));
        ssize_t r = ::pread(f.fd, buf, n, static_cast<off_t>(f.assetStart + f.pos));
        if (r < 0) return false;
        f.pos += r;
        outRead = static_cast<uint32_t>(r);
    } else {
        ssize_t r = ::read(f.fd, buf, toRead);
        if (r < 0) return false;
        outRead = static_cast<uint32_t>(r);
    }
    return true;
}

bool VfsWin32::writeFile(uint32_t handle, const void* buf, uint32_t toWrite, uint32_t& outWritten) {
    outWritten = 0;
    std::lock_guard<std::mutex> lk(mu_);
    auto it = handles_.find(handle);
    if (it == handles_.end() || !it->second.writable) return false;
    ssize_t w = ::write(it->second.fd, buf, toWrite);
    if (w < 0) return false;
    outWritten = static_cast<uint32_t>(w);
    return true;
}

int64_t VfsWin32::seekFile(uint32_t handle, int64_t offset, uint32_t moveMethod) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = handles_.find(handle);
    if (it == handles_.end()) return -1;
    auto& f = it->second;
    if (f.isAssetFd) {
        int64_t next = f.pos;
        if (moveMethod == 0) next = offset;
        else if (moveMethod == 1) next = f.pos + offset;
        else if (moveMethod == 2) next = f.assetLen + offset;
        if (next < 0) next = 0;
        if (next > f.assetLen) next = f.assetLen;
        f.pos = next;
        return f.pos;
    }
    int whence = (moveMethod == 0) ? SEEK_SET : (moveMethod == 1 ? SEEK_CUR : SEEK_END);
    return static_cast<int64_t>(::lseek(f.fd, static_cast<off_t>(offset), whence));
}

int64_t VfsWin32::fileSize(uint32_t handle) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = handles_.find(handle);
    if (it == handles_.end()) return -1;
    if (it->second.isAssetFd) return it->second.assetLen;
    struct stat st {};
    if (::fstat(it->second.fd, &st) != 0) return -1;
    return static_cast<int64_t>(st.st_size);
}

bool VfsWin32::setEndOfFile(uint32_t handle) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = handles_.find(handle);
    if (it == handles_.end() || !it->second.writable || it->second.fd < 0) return false;
    off_t cur = ::lseek(it->second.fd, 0, SEEK_CUR);
    if (cur < 0) return false;
    return ::ftruncate(it->second.fd, cur) == 0;
}

bool VfsWin32::getFileMmapInfo(uint32_t handle, int& outFd, int64_t& outBaseOffset, int64_t& outLen) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = handles_.find(handle);
    if (it == handles_.end() || it->second.fd < 0) return false;
    outFd = it->second.fd;
    if (it->second.isAssetFd) {
        outBaseOffset = it->second.assetStart;
        outLen = it->second.assetLen;
        return outLen > 0;
    }
    struct stat st {};
    if (::fstat(it->second.fd, &st) != 0 || st.st_size <= 0) return false;
    outBaseOffset = 0;
    outLen = static_cast<int64_t>(st.st_size);
    return true;
}

bool VfsWin32::flushFile(uint32_t handle) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = handles_.find(handle);
    if (it == handles_.end()) return false;
    if (it->second.writable && it->second.fd >= 0) ::fsync(it->second.fd);
    return true;
}

void VfsWin32::flushAllWritable() {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& kv : handles_) {
        if (kv.second.writable && kv.second.fd >= 0) {
            ::fsync(kv.second.fd);
        }
    }
}

bool VfsWin32::deleteFile(const std::string& winPath) {
    std::string rel = normalizeRelPath(winPath);
    if (rel.empty() || saveDir_.empty()) return false;
    std::string p = findCaseInsensitiveInDir(saveDir_, rel);
    if (p.empty()) return false;
    return ::unlink(p.c_str()) == 0;
}

bool VfsWin32::moveFile(const std::string& srcWinPath, const std::string& dstWinPath) {
    std::string srel = normalizeRelPath(srcWinPath);
    std::string drel = normalizeRelPath(dstWinPath);
    if (srel.empty() || drel.empty() || saveDir_.empty()) return false;
    std::string src = findCaseInsensitiveInDir(saveDir_, srel);
    if (src.empty()) return false;
    std::string dst = saveDir_ + "/" + drel;
    ensureParentDirs(dst);
    return ::rename(src.c_str(), dst.c_str()) == 0;
}

bool VfsWin32::fileExists(const std::string& winPath) {
    uint32_t h = openFile(winPath, 0x80000000u, 3);
    if (h == 0xFFFFFFFFu) return false;
    closeFile(h);
    return true;
}

bool VfsWin32::createDirectory(const std::string& winPath) {
    std::string rel = normalizeRelPath(winPath);
    if (rel.empty() || saveDir_.empty()) return true;
    return mkdirRecursive(saveDir_ + "/" + rel);
}

std::vector<std::string> VfsWin32::findMatching(const std::string& winPattern) {
    std::string norm = normalizeRelPath(winPattern);
    std::string dirRel, pat;
    size_t slash = norm.find_last_of('/');
    if (slash == std::string::npos) {
        pat = norm;
    } else {
        dirRel = norm.substr(0, slash);
        pat = norm.substr(slash + 1);
    }

    std::vector<std::string> results;
    auto addUnique = [&](const std::string& name) {
        std::string low = toLowerAscii(name);
        for (const auto& ex : results) {
            if (toLowerAscii(ex) == low) return;
        }
        results.push_back(name);
    };

    auto scanRoot = [&](const std::string& root) {
        if (root.empty()) return;
        std::string fullDir = dirRel.empty() ? root : findCaseInsensitiveInDir(root, dirRel);
        if (fullDir.empty()) return;
        DIR* d = opendir(fullDir.c_str());
        if (!d) return;
        while (struct dirent* ent = readdir(d)) {
            if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
            if (wildcardMatch(pat.c_str(), ent->d_name)) addUnique(ent->d_name);
        }
        closedir(d);
    };

    scanRoot(saveDir_);
    scanRoot(assetDir_);

#if defined(__ANDROID__) && defined(TB_ANDROID_APP)
    std::lock_guard<std::mutex> lk(mu_);
    std::string lowDir = toLowerAscii(dirRel);
    std::string altDir = lowDir.empty() ? "media" : ("media/" + lowDir);
    auto scanAndroidDir = [&](const std::string& targetDir) {
        for (const auto& kv : androidAssetIndex_) {
            const std::string& relLow = kv.first;
            std::string dPart, fPart;
            size_t sl = relLow.find_last_of('/');
            if (sl == std::string::npos) {
                fPart = relLow;
            } else {
                dPart = relLow.substr(0, sl);
                fPart = relLow.substr(sl + 1);
            }
            if (dPart == targetDir && wildcardMatch(pat.c_str(), fPart.c_str())) {
                size_t origSl = kv.second.find_last_of('/');
                addUnique(origSl == std::string::npos ? kv.second : kv.second.substr(origSl + 1));
            }
        }
    };
    scanAndroidDir(lowDir);
    if (results.empty() && lowDir.rfind("media", 0) != 0) {
        scanAndroidDir(altDir);
    }
#endif

    return results;
}

}  // namespace tb
