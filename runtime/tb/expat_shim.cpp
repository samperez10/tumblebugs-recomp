#include "expat_shim.h"
#include "../common/guest_arena.h"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace tb {

namespace {

struct XmlParserState {
    uint32_t userDataVa = 0;
    uint32_t startCbVa = 0;
    uint32_t endCbVa = 0;
    uint32_t charCbVa = 0;
    int errorCode = 0;
    int currentLine = 1;
    std::string pending;
    uint32_t scratchVa = 0;
    size_t scratchCap = 0;
};

std::mutex g_xmlMu;
uint32_t g_nextParserId = 0x50000100u;
std::unordered_map<uint32_t, XmlParserState> g_parsers;
uint32_t g_errOkStrVa = 0;
uint32_t g_errSynStrVa = 0;

void ensureScratch(XmlParserState& p, size_t need) {
    if (p.scratchCap >= need && p.scratchVa != 0) return;
    if (p.scratchVa != 0) guestArena().free(p.scratchVa);
    size_t allocSz = std::max<size_t>(need + 1024, 16384);
    p.scratchVa = guestArena().alloc(allocSz, true);
    p.scratchCap = p.scratchVa ? allocSz : 0;
}

std::string decodeEntities(const std::string& in) {
    if (in.find('&') == std::string::npos) return in;
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '&') {
            size_t semi = in.find(';', i + 1);
            if (semi != std::string::npos && semi - i <= 12) {
                std::string ent = in.substr(i + 1, semi - i - 1);
                if (ent == "amp") { out.push_back('&'); i = semi; continue; }
                if (ent == "lt") { out.push_back('<'); i = semi; continue; }
                if (ent == "gt") { out.push_back('>'); i = semi; continue; }
                if (ent == "quot") { out.push_back('"'); i = semi; continue; }
                if (ent == "apos") { out.push_back('\''); i = semi; continue; }
                if (!ent.empty() && ent[0] == '#') {
                    int base = 10;
                    const char* start = ent.c_str() + 1;
                    if (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X')) {
                        base = 16;
                        start = ent.c_str() + 2;
                    }
                    unsigned long code = std::strtoul(start, nullptr, base);
                    if (code > 0 && code < 128) {
                        out.push_back(static_cast<char>(code));
                        i = semi;
                        continue;
                    }
                }
            }
        }
        out.push_back(in[i]);
    }
    return out;
}

void callGuestStart(CpuContext* ctx, XmlParserState& p, const std::string& name,
                    const std::vector<std::pair<std::string, std::string>>& attrs) {
    if (p.startCbVa == 0) return;

    size_t need = name.size() + 1 + (attrs.size() * 2 + 1) * 4 + 16;
    for (const auto& kv : attrs) need += kv.first.size() + 1 + kv.second.size() + 1;
    ensureScratch(p, need);
    if (!p.scratchVa) return;

    uint8_t* mem = ctx->mem;
    uint32_t cur = p.scratchVa;
    uint32_t nameVa = cur;
    std::memcpy(mem + cur, name.c_str(), name.size() + 1);
    cur = (cur + static_cast<uint32_t>(name.size() + 1) + 3u) & ~3u;

    uint32_t ptrTableVa = cur;
    uint32_t strCur = ptrTableVa + static_cast<uint32_t>((attrs.size() * 2 + 1) * 4);
    for (size_t i = 0; i < attrs.size(); ++i) {
        uint32_t kVa = strCur;
        std::memcpy(mem + strCur, attrs[i].first.c_str(), attrs[i].first.size() + 1);
        strCur += static_cast<uint32_t>(attrs[i].first.size() + 1);
        uint32_t vVa = strCur;
        std::memcpy(mem + strCur, attrs[i].second.c_str(), attrs[i].second.size() + 1);
        strCur += static_cast<uint32_t>(attrs[i].second.size() + 1);
        mem_wr32(mem, ptrTableVa + static_cast<uint32_t>(i * 8), kVa);
        mem_wr32(mem, ptrTableVa + static_cast<uint32_t>(i * 8 + 4), vVa);
    }
    mem_wr32(mem, ptrTableVa + static_cast<uint32_t>(attrs.size() * 8), 0u);

    // cdecl: void start(void* userData, const char* name, const char** atts)
    uint32_t savedEsp = ctx->esp;
    push32(ctx, ptrTableVa);
    push32(ctx, nameVa);
    push32(ctx, p.userDataVa);
    push32(ctx, 0xDEAD00C1u);
    recomp_dispatch(ctx, p.startCbVa);
    ctx->esp = savedEsp;
}

void callGuestEnd(CpuContext* ctx, XmlParserState& p, const std::string& name) {
    if (p.endCbVa == 0) return;
    ensureScratch(p, name.size() + 16);
    if (!p.scratchVa) return;
    std::memcpy(ctx->mem + p.scratchVa, name.c_str(), name.size() + 1);

    // cdecl: void end(void* userData, const char* name)
    uint32_t savedEsp = ctx->esp;
    push32(ctx, p.scratchVa);
    push32(ctx, p.userDataVa);
    push32(ctx, 0xDEAD00C2u);
    recomp_dispatch(ctx, p.endCbVa);
    ctx->esp = savedEsp;
}

void callGuestChars(CpuContext* ctx, XmlParserState& p, const std::string& text) {
    if (p.charCbVa == 0 || text.empty()) return;
    ensureScratch(p, text.size() + 16);
    if (!p.scratchVa) return;
    std::memcpy(ctx->mem + p.scratchVa, text.data(), text.size());
    ctx->mem[p.scratchVa + text.size()] = '\0';

    // cdecl: void chars(void* userData, const char* s, int len)
    uint32_t savedEsp = ctx->esp;
    push32(ctx, static_cast<uint32_t>(text.size()));
    push32(ctx, p.scratchVa);
    push32(ctx, p.userDataVa);
    push32(ctx, 0xDEAD00C3u);
    recomp_dispatch(ctx, p.charCbVa);
    ctx->esp = savedEsp;
}

void countNewlines(const std::string& s, size_t from, size_t to, int& line) {
    for (size_t i = from; i < to && i < s.size(); ++i) {
        if (s[i] == '\n') ++line;
    }
}

bool parseBuffer(CpuContext* ctx, XmlParserState& p, bool isFinal) {
    const std::string& buf = p.pending;
    size_t pos = 0;
    const size_t n = buf.size();

    while (pos < n) {
        if (buf[pos] != '<') {
            size_t lt = buf.find('<', pos);
            if (lt == std::string::npos) {
                if (!isFinal) {
                    // Emit complete text up to any trailing partial '&' entity
                    size_t amp = buf.rfind('&');
                    if (amp != std::string::npos && amp >= pos && n - amp < 16) {
                        if (amp > pos) {
                            countNewlines(buf, pos, amp, p.currentLine);
                            callGuestChars(ctx, p, decodeEntities(buf.substr(pos, amp - pos)));
                        }
                        pos = amp;
                        break;
                    }
                }
                countNewlines(buf, pos, n, p.currentLine);
                callGuestChars(ctx, p, decodeEntities(buf.substr(pos)));
                pos = n;
                break;
            }
            countNewlines(buf, pos, lt, p.currentLine);
            callGuestChars(ctx, p, decodeEntities(buf.substr(pos, lt - pos)));
            pos = lt;
            continue;
        }

        // Starts with '<'
        if (pos + 1 >= n) {
            if (isFinal) { p.errorCode = 2; return false; }
            break;
        }

        // Comment: <!-- ... -->
        if (buf.compare(pos, 4, "<!--") == 0) {
            size_t end = buf.find("-->", pos + 4);
            if (end == std::string::npos) {
                if (isFinal) { p.errorCode = 2; return false; }
                break;
            }
            countNewlines(buf, pos, end + 3, p.currentLine);
            pos = end + 3;
            continue;
        }

        // CDATA: <![CDATA[ ... ]]>
        if (buf.compare(pos, 9, "<![CDATA[") == 0) {
            size_t end = buf.find("]]>", pos + 9);
            if (end == std::string::npos) {
                if (isFinal) { p.errorCode = 2; return false; }
                break;
            }
            countNewlines(buf, pos, end + 3, p.currentLine);
            callGuestChars(ctx, p, buf.substr(pos + 9, end - (pos + 9)));
            pos = end + 3;
            continue;
        }

        // Processing instruction <? ... ?> or DOCTYPE <! ... >
        if (buf[pos + 1] == '?' || buf[pos + 1] == '!') {
            size_t gt = buf.find('>', pos + 2);
            if (gt == std::string::npos) {
                if (isFinal) { p.errorCode = 2; return false; }
                break;
            }
            countNewlines(buf, pos, gt + 1, p.currentLine);
            pos = gt + 1;
            continue;
        }

        // Find closing '>' outside quotes
        size_t gt = pos + 1;
        char inQuote = 0;
        bool foundGt = false;
        while (gt < n) {
            char c = buf[gt];
            if (inQuote) {
                if (c == inQuote) inQuote = 0;
            } else {
                if (c == '"' || c == '\'') inQuote = c;
                else if (c == '>') { foundGt = true; break; }
            }
            ++gt;
        }
        if (!foundGt) {
            if (isFinal) { p.errorCode = 2; return false; }
            break;
        }

        size_t tagStart = pos + 1;
        size_t tagEnd = gt;
        countNewlines(buf, pos, gt + 1, p.currentLine);
        pos = gt + 1;

        // Closing tag: </name>
        if (tagStart < tagEnd && buf[tagStart] == '/') {
            size_t i = tagStart + 1;
            while (i < tagEnd && std::isspace(static_cast<unsigned char>(buf[i]))) ++i;
            size_t j = i;
            while (j < tagEnd && !std::isspace(static_cast<unsigned char>(buf[j]))) ++j;
            callGuestEnd(ctx, p, buf.substr(i, j - i));
            continue;
        }

        // Opening or self-closing tag
        bool selfClose = false;
        while (tagEnd > tagStart && std::isspace(static_cast<unsigned char>(buf[tagEnd - 1]))) --tagEnd;
        if (tagEnd > tagStart && buf[tagEnd - 1] == '/') {
            selfClose = true;
            --tagEnd;
        }

        size_t i = tagStart;
        while (i < tagEnd && std::isspace(static_cast<unsigned char>(buf[i]))) ++i;
        size_t nameEnd = i;
        while (nameEnd < tagEnd && !std::isspace(static_cast<unsigned char>(buf[nameEnd])) && buf[nameEnd] != '/') {
            ++nameEnd;
        }
        std::string tagName = buf.substr(i, nameEnd - i);
        i = nameEnd;

        std::vector<std::pair<std::string, std::string>> attrs;
        while (i < tagEnd) {
            while (i < tagEnd && std::isspace(static_cast<unsigned char>(buf[i]))) ++i;
            if (i >= tagEnd) break;
            size_t ks = i;
            while (i < tagEnd && buf[i] != '=' && !std::isspace(static_cast<unsigned char>(buf[i]))) ++i;
            std::string key = buf.substr(ks, i - ks);
            while (i < tagEnd && std::isspace(static_cast<unsigned char>(buf[i]))) ++i;
            if (i < tagEnd && buf[i] == '=') ++i;
            while (i < tagEnd && std::isspace(static_cast<unsigned char>(buf[i]))) ++i;
            std::string val;
            if (i < tagEnd && (buf[i] == '"' || buf[i] == '\'')) {
                char q = buf[i++];
                size_t vs = i;
                while (i < tagEnd && buf[i] != q) ++i;
                val = decodeEntities(buf.substr(vs, i - vs));
                if (i < tagEnd && buf[i] == q) ++i;
            } else {
                size_t vs = i;
                while (i < tagEnd && !std::isspace(static_cast<unsigned char>(buf[i]))) ++i;
                val = decodeEntities(buf.substr(vs, i - vs));
            }
            if (!key.empty()) attrs.emplace_back(std::move(key), std::move(val));
        }

        callGuestStart(ctx, p, tagName, attrs);
        if (selfClose) {
            callGuestEnd(ctx, p, tagName);
        }
    }

    p.pending.erase(0, pos);
    return true;
}

}  // namespace

void expatResetAll() {
    std::lock_guard<std::mutex> lk(g_xmlMu);
    for (auto& kv : g_parsers) {
        if (kv.second.scratchVa) guestArena().free(kv.second.scratchVa);
    }
    g_parsers.clear();
}

}  // namespace tb

extern "C" {

void imp_libexpat_XML_ParserCreate(CpuContext* ctx) {
    using namespace tb;
    std::lock_guard<std::mutex> lk(g_xmlMu);
    uint32_t id = g_nextParserId++;
    g_parsers[id] = XmlParserState{};
    cdecl_ret(ctx, id);
}

void imp_libexpat_XML_ParserFree(CpuContext* ctx) {
    using namespace tb;
    uint32_t id = w32_arg(ctx, 0);
    std::lock_guard<std::mutex> lk(g_xmlMu);
    auto it = g_parsers.find(id);
    if (it != g_parsers.end()) {
        if (it->second.scratchVa) guestArena().free(it->second.scratchVa);
        g_parsers.erase(it);
    }
    cdecl_ret(ctx, 0);
}

void imp_libexpat_XML_SetUserData(CpuContext* ctx) {
    using namespace tb;
    uint32_t id = w32_arg(ctx, 0);
    uint32_t ud = w32_arg(ctx, 1);
    std::lock_guard<std::mutex> lk(g_xmlMu);
    auto it = g_parsers.find(id);
    if (it != g_parsers.end()) it->second.userDataVa = ud;
    cdecl_ret(ctx, 0);
}

void imp_libexpat_XML_SetElementHandler(CpuContext* ctx) {
    using namespace tb;
    uint32_t id = w32_arg(ctx, 0);
    uint32_t startCb = w32_arg(ctx, 1);
    uint32_t endCb = w32_arg(ctx, 2);
    std::lock_guard<std::mutex> lk(g_xmlMu);
    auto it = g_parsers.find(id);
    if (it != g_parsers.end()) {
        it->second.startCbVa = startCb;
        it->second.endCbVa = endCb;
    }
    cdecl_ret(ctx, 0);
}

void imp_libexpat_XML_SetCharacterDataHandler(CpuContext* ctx) {
    using namespace tb;
    uint32_t id = w32_arg(ctx, 0);
    uint32_t charCb = w32_arg(ctx, 1);
    std::lock_guard<std::mutex> lk(g_xmlMu);
    auto it = g_parsers.find(id);
    if (it != g_parsers.end()) it->second.charCbVa = charCb;
    cdecl_ret(ctx, 0);
}

void imp_libexpat_XML_Parse(CpuContext* ctx) {
    using namespace tb;
    uint32_t id = w32_arg(ctx, 0);
    uint32_t sVa = w32_arg(ctx, 1);
    int32_t len = static_cast<int32_t>(w32_arg(ctx, 2));
    int32_t isFinal = static_cast<int32_t>(w32_arg(ctx, 3));

    XmlParserState* p = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_xmlMu);
        auto it = g_parsers.find(id);
        if (it == g_parsers.end()) {
            cdecl_ret(ctx, 0);
            return;
        }
        p = &it->second;
    }

    if (sVa && len > 0) {
        const char* src = reinterpret_cast<const char*>(ctx->mem + sVa);
        // Strip UTF-8 BOM at start of document
        size_t off = 0;
        if (p->pending.empty() && p->currentLine == 1 && len >= 3 &&
            static_cast<uint8_t>(src[0]) == 0xEF &&
            static_cast<uint8_t>(src[1]) == 0xBB &&
            static_cast<uint8_t>(src[2]) == 0xBF) {
            off = 3;
        }
        p->pending.append(src + off, static_cast<size_t>(len) - off);
    }

    bool ok = parseBuffer(ctx, *p, isFinal != 0);
    cdecl_ret(ctx, ok ? 1u : 0u);
}

void imp_libexpat_XML_GetErrorCode(CpuContext* ctx) {
    using namespace tb;
    uint32_t id = w32_arg(ctx, 0);
    std::lock_guard<std::mutex> lk(g_xmlMu);
    auto it = g_parsers.find(id);
    cdecl_ret(ctx, (it != g_parsers.end()) ? static_cast<uint32_t>(it->second.errorCode) : 0u);
}

void imp_libexpat_XML_ErrorString(CpuContext* ctx) {
    using namespace tb;
    uint32_t code = w32_arg(ctx, 0);
    if (!g_errOkStrVa) {
        g_errOkStrVa = guestArena().allocStaticStringA("no error");
        g_errSynStrVa = guestArena().allocStaticStringA("syntax error");
    }
    cdecl_ret(ctx, code == 0 ? g_errOkStrVa : g_errSynStrVa);
}

void imp_libexpat_XML_GetCurrentLineNumber(CpuContext* ctx) {
    using namespace tb;
    uint32_t id = w32_arg(ctx, 0);
    std::lock_guard<std::mutex> lk(g_xmlMu);
    auto it = g_parsers.find(id);
    cdecl_ret(ctx, (it != g_parsers.end()) ? static_cast<uint32_t>(it->second.currentLine) : 1u);
}

}  // extern "C"
