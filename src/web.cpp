/* web.cpp - 网页抓书（HTTP/HTTPS GET + 目录解析 + 逐章抓取）
 * ============================================================================
 * 这个文件只干一件事：把一个"在线阅读页"变成一份能交给 BookLoad 的纯文本。
 *
 * 流程（每一步都在下面有对应函数）：
 *   1. WebFetchUrl      抓目录页（WinInet，跟随重定向，原始字节不转码）
 *   2. BytesToText      按与打开本地文件完全相同的规则解码（BOM/UTF-8/GBK 自动识别）
 *   3. ExtractLinks     从 HTML 里抠出 <a href> 链接与链接文字
 *   4. 过滤             只要"看起来像章节标题"的链接（与分章用同一判定）
 *   5. 逐章 WebFetchUrl + FormatHtmlToText，按目录顺序拼起来
 *   6. WebCachePath 落盘成 UTF-8 txt，交给 UiOpenFile 打开
 *
 * 为什么不用 DOM/正则库：exe 要保持几百 KB、零第三方依赖。网页的 <a> 结构足够简单，
 * 一个状态机扫一遍就够，而且不会因为页面里出现畸形标签就整页解析失败。
 * ============================================================================ */

#include "web.h"
#include "format.h"
#include "source.h"      /* BookSource / SourceList / SourceCurrent */
#include "common.h"      /* BytesToText / BookLooksLikeChapterTitle（实现在 book.cpp） */

#include <wininet.h>
#include <shlobj.h>
#include <cstdio>
#include <cstring>
#include <regex>         /* 书源规则用正则表示，标准库自带，不增加体积 */
#include <algorithm>     /* std::stable_sort / std::min（1.8.4 起合并目录要排序） */
#include <thread>        /* 1.8.0：多书源并发搜索 */
#include <exception>     /* std::exception（regxx 规则写坏时 std::regex_error 会抛） */

/* ---------------- 上限：防止被"全书一万章"的站点拖死 ---------------- */

static const int    kMaxChapters   = 6000;         /* 最多抓多少章 */
static const int    kMaxPageBytes  = 8 * 1024 * 1024;  /* 单页最大 8 MB */
static const size_t kMaxTotalChars = 40u * 1000 * 1000; /* 全文最多 4000 万字符 */
static const int    kMaxErrInARow  = 5;            /* 连续失败这么多次就放弃 */

/* ---------------- 编码转换（只在本文件用，所以不放进公共头） ---------------- */

/* ---------------- 字符串小工具 ---------------- */

/* 去首尾空白（含全角空格、\r\n\t）。网页里链接文字常带换行和缩进。 */
static std::wstring TrimW(const std::wstring& s)
{
    size_t a = 0, b = s.size();
    while (a < b) {
        wchar_t c = s[a];
        if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == 0x3000 || c == 0xA0) a++;
        else break;
    }
    while (b > a) {
        wchar_t c = s[b - 1];
        if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == 0x3000 || c == 0xA0) b--;
        else break;
    }
    return s.substr(a, b - a);
}

/* ASCII 小写化一个字符（只用于比较标签名/属性名，中文原样返回）。 */
static wchar_t LowerW(wchar_t c)
{
    if (c >= L'A' && c <= L'Z') return (wchar_t)(c - L'A' + L'a');
    return c;
}

/* 在 hay 里从 from 开始找子串 needle（ASCII 大小写不敏感）。找不到返回 npos。 */
static size_t FindCI(const std::wstring& hay, const std::wstring& needle, size_t from)
{
    if (needle.empty() || hay.size() < needle.size()) return std::wstring::npos;
    for (size_t i = from; i + needle.size() <= hay.size(); i++) {
        size_t k = 0;
        for (; k < needle.size(); k++) {
            if (LowerW(hay[i + k]) != LowerW(needle[k])) break;
        }
        if (k == needle.size()) return i;
    }
    return std::wstring::npos;
}

/* 把搜索结果里的书名再洗一遍。有些站为了 SEO 会在书名前面编号、后面缀
 * 作者/"【完结】"/分类，例如 52书库 的
 *   <h4>2. <em>凡人</em><em>修</em><em>仙传</em>_忘语【完结】</h4>
 * 直接拿来当书名，书架和书源列表里会显示成"2. 凡人修仙传_忘语【完结】"，
 * 又长又乱、还会被后面的书名去重逻辑判成两本不同的书。
 * 这里只做两件最稳的事：去掉开头的"序号."，截断到第一个分隔符。 */
static std::wstring CleanBookTitle(const std::wstring& raw)
{
    std::wstring t = TrimW(raw);
    if (t.empty()) return t;

    /* 1. 开头的 "2. " / "12、" 这种序号 */
    size_t i = 0;
    while (i < t.size() && t[i] >= L'0' && t[i] <= L'9') i++;
    if (i > 0 && i + 1 < t.size() && (t[i] == L'.' || t[i] == L'、' || t[i] == L'）' || t[i] == L')')) {
        t = TrimW(t.substr(i + 1));
    }

    /* 2. 后面的 _作者 / 【完结】 / (连载) 一律砍掉，只留书名本身。
     *    分隔符必须离得够远（>= 2 个字），否则像 "《x》" 这种正常书名会被切坏。 */
    const wchar_t* seps[] = { L"_", L"【", L"[", L"（连载", L"(连载", L" - ", L"|" };
    for (int k = 0; k < 7; k++) {
        size_t pos = t.find(seps[k]);
        if (pos != std::wstring::npos && pos >= 2) {
            t = TrimW(t.substr(0, pos));
            break;
        }
    }
    return t;
}

/* 把 HTML 文本片段里的 &nbsp; 之类最常见实体换成字符，并去掉内部标签。
 * 只处理链接文字，所以不需要完整实体表（完整版在 format.cpp 的 DecodeEntities 里，
 * 那是给正文用的）。 */
static std::wstring LinkTextToPlain(const std::wstring& raw)
{
    std::wstring out;
    bool inTag = false;
    for (size_t i = 0; i < raw.size(); i++) {
        wchar_t c = raw[i];
        if (c == L'<') { inTag = true; continue; }
        if (c == L'>') { inTag = false; continue; }
        if (inTag) continue;
        if (c == L'&') {
            size_t semi = raw.find(L';', i);
            if (semi != std::wstring::npos && semi - i <= 8) {
                std::wstring ent = raw.substr(i + 1, semi - i - 1);
                if (ent == L"nbsp") { out += L' '; i = semi; continue; }
                if (ent == L"amp")  { out += L'&'; i = semi; continue; }
                if (ent == L"lt")   { out += L'<'; i = semi; continue; }
                if (ent == L"gt")   { out += L'>'; i = semi; continue; }
                if (ent == L"quot") { out += L'"'; i = semi; continue; }
                if (ent == L"#12288") { out += L' '; i = semi; continue; }
                /* 数字实体：目录页里 &#31532; 这种写法很常见（"第"），
                 * 原来只认写死的 #12288，其余数字实体原样留着，章节名对不上
                 * 就被当成非章节整条丢掉 —— 遇到整站这么写的，目录会全空。 */
                if (!ent.empty() && ent[0] == L'#') {
                    unsigned long v = 0;
                    bool ok2 = true;
                    if (ent.size() > 2 && (ent[1] == L'x' || ent[1] == L'X')) {
                        for (size_t k = 2; k < ent.size(); k++) {
                            wchar_t c2 = ent[k];
                            int d2;
                            if (c2 >= L'0' && c2 <= L'9') d2 = c2 - L'0';
                            else if (c2 >= L'a' && c2 <= L'f') d2 = c2 - L'a' + 10;
                            else if (c2 >= L'A' && c2 <= L'F') d2 = c2 - L'A' + 10;
                            else { ok2 = false; break; }
                            v = v * 16 + (unsigned long)d2;
                        }
                    } else if (ent.size() > 1) {
                        for (size_t k = 1; k < ent.size(); k++) {
                            wchar_t c2 = ent[k];
                            if (c2 < L'0' || c2 > L'9') { ok2 = false; break; }
                            v = v * 10 + (unsigned long)(c2 - L'0');
                        }
                    } else {
                        ok2 = false;
                    }
                    if (ok2 && v > 0 && v <= 0xFFFF) { out += (wchar_t)v; i = semi; continue; }
                }
            }
        }
        out += c;
    }
    return TrimW(out);
}

/* ---------------- 网址处理 ---------------- */

/* 是不是网址。只看开头，容忍前后空白。 */
bool WebIsUrl(const std::wstring& s)
{
    std::wstring t = TrimW(s);
    if (t.size() < 8) return false;
    return FindCI(t, L"http://", 0) == 0 || FindCI(t, L"https://", 0) == 0;
}

/* 从网址里取出 "scheme://host[:port]" 这一段（不含路径）。用于拼绝对地址与判同站。 */
static std::wstring UrlOrigin(const std::wstring& url)
{
    size_t p = url.find(L"://");
    if (p == std::wstring::npos) return std::wstring();
    size_t start = p + 3;
    size_t e = url.find_first_of(L"/?#", start);
    if (e == std::wstring::npos) e = url.size();
    std::wstring scheme = url.substr(0, p);
    for (size_t i = 0; i < scheme.size(); i++) scheme[i] = LowerW(scheme[i]);
    return scheme + L"://" + url.substr(start, e - start);
}

/* 取网址的目录部分（去掉 ?query 和 #fragment，再砍掉最后一个 '/' 之后的东西）。 */
static std::wstring UrlDir(const std::wstring& url)
{
    std::wstring u = url;
    size_t q = u.find_first_of(L"?#");
    if (q != std::wstring::npos) u = u.substr(0, q);
    size_t sl = u.rfind(L'/');
    if (sl == std::wstring::npos) return u + L"/";
    /* "http://a.com" 这种没有路径的情况，rfind('/') 会落在 "//" 上，要补一个斜杠 */
    if (sl + 1 == u.size()) return u;
    return u.substr(0, sl + 1);
}

/* 规范化路径里的 "." 和 ".."（只处理路径部分，scheme://host 原样保留）。 */
static std::wstring NormalizePathDots(const std::wstring& url)
{
    size_t p = url.find(L"://");
    if (p == std::wstring::npos) return url;
    size_t pathStart = url.find(L'/', p + 3);
    if (pathStart == std::wstring::npos) return url;
    std::wstring head = url.substr(0, pathStart);
    std::wstring path = url.substr(pathStart);

    std::vector<std::wstring> segs;
    size_t i = 0;
    while (i <= path.size()) {
        size_t j = path.find(L'/', i);
        if (j == std::wstring::npos) j = path.size();
        std::wstring seg = path.substr(i, j - i);
        if (seg == L".") {
            /* 忽略 */
        } else if (seg == L"..") {
            if (!segs.empty()) segs.pop_back();
        } else if (!seg.empty()) {
            segs.push_back(seg);
        }
        if (j == path.size()) break;
        i = j + 1;
    }
    std::wstring out = head;
    for (size_t k = 0; k < segs.size(); k++) { out += L'/'; out += segs[k]; }
    if (!segs.empty() && path.size() && path[path.size() - 1] == L'/') out += L'/';
    if (segs.empty()) out += L'/';
    return out;
}

/* 相对链接 → 绝对链接。
 * 处理四种写法：完整网址、协议相对 "//host/x"、根相对 "/x"、普通相对 "x/y"。
 * 认不出来的一律返回空串（调用方会跳过这条链接）。 */
static std::wstring UrlResolve(const std::wstring& base, const std::wstring& href)
{
    std::wstring h = TrimW(href);
    if (h.empty()) return std::wstring();
    if (h[0] == L'#') return std::wstring();                  /* 页内锚点没有意义 */
    if (FindCI(h, L"http://", 0) == 0 || FindCI(h, L"https://", 0) == 0) return h;
    if (FindCI(h, L"javascript:", 0) == 0 || FindCI(h, L"mailto:", 0) == 0) return std::wstring();

    std::wstring origin = UrlOrigin(base);
    if (origin.empty()) return std::wstring();

    if (h.size() >= 2 && h[0] == L'/' && h[1] == L'/') return origin.substr(0, origin.find(L"://") + 1) + h;
    if (h[0] == L'/') return origin + h;

    std::wstring u = UrlDir(base) + h;
    return NormalizePathDots(u);
}

/* ---------------- HTML 解析 ---------------- */

/* 从 HTML 里取出 <title> 的文字，作为书名。没有就返回空串。 */
static std::wstring ExtractTitle(const std::wstring& html)
{
    size_t a = FindCI(html, L"<title", 0);
    if (a == std::wstring::npos) return std::wstring();
    size_t gt = html.find(L'>', a);
    if (gt == std::wstring::npos) return std::wstring();
    size_t b = FindCI(html, L"</title", gt);
    if (b == std::wstring::npos) return std::wstring();
    std::wstring t = LinkTextToPlain(html.substr(gt + 1, b - gt - 1));
    /* 站名常见后缀 "_小说站名" / "- 某某网"，砍掉，只留书名 */
    const wchar_t* seps[] = { L"_", L" - ", L"|", L"－", L"—" };
    for (int i = 0; i < 5; i++) {
        size_t pos = t.find(seps[i]);
        if (pos != std::wstring::npos && pos >= 2) { t = TrimW(t.substr(0, pos)); break; }
    }
    return t;
}

/* 一条链接：绝对地址 + 链接文字。 */
struct RawLink {
    std::wstring url;
    std::wstring text;
};

/* 扫一遍 HTML，抠出所有 <a href="...">文字</a>。
 * 用状态机而不是正则：畸形 HTML（少闭合、属性不引号）也不会把整页搞崩。 */
static void ExtractLinks(const std::wstring& html, const std::wstring& base,
                         std::vector<RawLink>& out)
{
    size_t i = 0;
    const size_t n = html.size();
    while (i + 2 < n) {
        size_t a = FindCI(html, L"<a", i);
        if (a == std::wstring::npos) break;
        /* 必须是 <a 后面跟空白或 '>'，否则 <abbr>/<area> 会误命中 */
        if (a + 2 < n && html[a + 2] != L' ' && html[a + 2] != L'\t' && html[a + 2] != L'\r'
            && html[a + 2] != L'\n' && html[a + 2] != L'>') { i = a + 2; continue; }

        size_t tagEnd = html.find(L'>', a);
        if (tagEnd == std::wstring::npos) break;
        std::wstring tag = html.substr(a, tagEnd - a + 1);

        /* href="..." / href='...' / href=xxx 三种写法都认 */
        std::wstring href;
        size_t hp = FindCI(tag, L"href", 0);
        if (hp != std::wstring::npos && hp + 4 < tag.size() && tag[hp + 4] == L'=') {
            size_t v = hp + 5;
            if (v < tag.size() && (tag[v] == L'"' || tag[v] == L'\'')) {
                wchar_t q = tag[v];
                size_t e = tag.find(q, v + 1);
                if (e != std::wstring::npos) href = tag.substr(v + 1, e - v - 1);
            } else {
                size_t e = tag.find_first_of(L" \t\r\n>", v);
                href = tag.substr(v, (e == std::wstring::npos ? tag.size() : e) - v);
            }
        }

        size_t close = FindCI(html, L"</a", tagEnd);
        if (close == std::wstring::npos) break;

        if (!href.empty()) {
            std::wstring abs = UrlResolve(base, href);
            if (!abs.empty()) {
                RawLink lk;
                lk.url = abs;
                lk.text = LinkTextToPlain(html.substr(tagEnd + 1, close - tagEnd - 1));
                out.push_back(lk);
            }
        }
        i = close + 3;
    }
}

/* 把一堆链接过滤成"章节列表"：文字像章节名、同站、长度合理、去掉重复与导航链接。
 * 排序保持页面顺序 —— 目录页的顺序就是章节顺序。 */
static void FilterChapters(const std::vector<RawLink>& in, const std::wstring& base,
                           std::vector<RawLink>& out)
{
    std::wstring origin = UrlOrigin(base);
    std::vector<std::wstring> seen;
    for (size_t i = 0; i < in.size(); i++) {
        const RawLink& lk = in[i];
        if (lk.text.empty() || lk.text.size() > 48) continue;
        if (!BookLooksLikeChapterTitle(lk.text)) continue;
        /* 同站过滤：跨站的"推荐阅读"链接不是这本书的章节 */
        if (!origin.empty() && UrlOrigin(lk.url) != origin) continue;
        bool dup = false;
        for (size_t k = 0; k < seen.size(); k++) if (seen[k] == lk.url) { dup = true; break; }
        if (dup) continue;
        seen.push_back(lk.url);
        out.push_back(lk);
        if ((int)out.size() >= kMaxChapters) break;
    }
}

/* ---------------- WinInet 抓取 ---------------- */

/* 两个会话句柄：一个走系统代理（PRECONFIG），一个强制直连（DIRECT）。
 * 为什么要两份：公司/校园网常配代理，而本机测试或内网地址又不该走代理。
 * 先用系统配置试一次，失败再直连试一次，两条路都失败才报错 —— 用户不用懂代理。 */
static HINTERNET s_inetProxy  = nullptr;
static HINTERNET s_inetDirect = nullptr;

/* 1.8.0：多书源并发搜索会让好几个线程同时抓网页，上面两个句柄就成了共享状态：
 *   - InetHandle 里"看到空就建"是典型的 check-then-act，两个线程会各建一个，
 *     其中一个被后写的覆盖掉（句柄泄漏，且可能有人在用被关掉的旧句柄）；
 *   - InetCloseAll 可能在别的线程正用会话时把句柄关掉，那次请求就直接失败。
 * 所以：句柄创建/关闭用一把 SRW 锁，并记一个"在途请求数"，收尾时若还有请求在跑
 * 就不关（会话留着下次复用，进程退出时系统统一回收）。 */
static SRWLOCK s_inetLock = SRWLOCK_INIT;
static LONG    s_inetActive = 0;        /* 正在用 WinInet 会话的线程数 */

static HINTERNET InetHandle(bool direct)
{
    HINTERNET& slot = direct ? s_inetDirect : s_inetProxy;
    AcquireSRWLockExclusive(&s_inetLock);
    if (!slot) {
        slot = InternetOpenW(L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) NovelReader/1.0",
                             direct ? INTERNET_OPEN_TYPE_DIRECT : INTERNET_OPEN_TYPE_PRECONFIG,
                             nullptr, nullptr, 0);
    }
    HINTERNET ret = slot;
    ReleaseSRWLockExclusive(&s_inetLock);
    return ret;
}

/* 进程退出前不用特意关，系统会回收；但抓书结束时关掉更干净（也便于再抓一次时重建）。
 * 有别的线程还在用会话时直接跳过：关掉正在被使用的句柄会让那次抓取莫名失败。 */
static void InetCloseAll()
{
    if (InterlockedCompareExchange(&s_inetActive, 0, 0) > 0) return;
    AcquireSRWLockExclusive(&s_inetLock);
    if (s_inetProxy) { InternetCloseHandle(s_inetProxy); s_inetProxy = nullptr; }
    if (s_inetDirect) { InternetCloseHandle(s_inetDirect); s_inetDirect = nullptr; }
    ReleaseSRWLockExclusive(&s_inetLock);
}

/* ---------------- curl.exe 兜底 ----------------
 * 为什么需要这一层：有些站点（例如无忧书城）挂在 Cloudflare 后面，
 * 会按 TLS 指纹把 Windows 自带的 Schannel（WinInet / WinHTTP 都用它）判成机器人，
 * 直接回 403 加一张 "Just a moment..." 的 JS 挑战页。而 Windows 10 1803 以后
 * 系统自带 C:\Windows\System32\curl.exe（用 OpenSSL，指纹和浏览器接近），
 * 同一个网址它能正常拿到 200。所以 WinInet 两条路都失败时，调一次系统 curl.exe 兜底：
 * 既不增加任何第三方依赖，也不用把几十 MB 的浏览器内核塞进这个 500 KB 的小程序。
 * 找不到 curl.exe 就如实报错，让用户知道是这台机器的限制。 */
static bool FetchOnceCurl(const std::wstring& url, std::string& body, std::wstring& finalUrl,
                          std::wstring& err, int timeoutMs)
{
    body.clear();
    finalUrl = url;

    wchar_t curl[MAX_PATH] = {0};
    if (SearchPathW(nullptr, L"curl.exe", nullptr, MAX_PATH, curl, nullptr) == 0) {
        err = L"系统里找不到 curl.exe（Windows 10 1803 以后自带），换台机器或升级系统再试。";
        return false;
    }

    /* 临时文件放 %TEMP%\NovelReaderCurl\，抓完立刻删，不留垃圾 */
    wchar_t tmpDir[MAX_PATH] = {0};
    GetTempPathW(MAX_PATH, tmpDir);
    std::wstring dir = std::wstring(tmpDir) + L"NovelReaderCurl";
    CreateDirectoryW(dir.c_str(), nullptr);
    /* 临时文件名必须唯一：多书源并发搜索时好几个线程同时走 curl，
     * 只用 GetTickCount（15.6ms 一跳）命名，同一跳里的两个线程会撞名，
     * 一个线程读到另一个线程的半截文件，甚至把对方正在写的文件删掉。
     * 所以再拼上线程 id 和一个进程内自增序号。 */
    static LONG s_tmpSeq = 0;
    LONG seq = InterlockedIncrement(&s_tmpSeq);
    wchar_t name[80];
    swprintf(name, 80, L"\\f%08x_%04x_%08x.html", (unsigned)GetTickCount(),
             (unsigned)(GetCurrentThreadId() & 0xFFFF), (unsigned)seq);
    std::wstring outPath = dir + name;

    int ms = timeoutMs > 0 ? timeoutMs : 15000;
    wchar_t sec[16];
    swprintf(sec, 16, L"%d", (ms + 999) / 1000);

    /* -s 静默、-L 跟跳转、--compressed 让 curl 自己解 gzip、-o 落文件。
     * UA 与请求头都照 Chrome 抄：有的站点（例如走 Cloudflare 的）会拿
     * 请求头缺项 + TLS 指纹做机器人判定，头越像浏览器，被拦的概率越低。 */
    /* 安全：URL 来自网页/剪贴板，是不可信数据。直接拼进命令行时，URL 里一个 `"`
     * 就能截断参数，把后半段变成新的 curl 参数（例如 -o 写进启动目录 → 任意文件
     * 写入 / 开机自启）。curl 的 URL 参数没法安全转义引号，所以这里直接拒绝。 */
    if (url.find_first_of(L"\"\r\n") != std::wstring::npos) {
        err = L"网址里含有引号或换行，出于安全考虑拒绝抓取。";
        return false;
    }
    if (url.compare(0, 7, L"http://") != 0 && url.compare(0, 8, L"https://") != 0) {
        err = L"只支持 http:// 或 https:// 开头的网址。";
        return false;
    }
    std::wstring cmd = L"\"";
    cmd += curl;
    cmd += L"\" -s -L --compressed --max-time ";
    cmd += sec;
    cmd += L" -A \"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
           L"(KHTML, like Gecko) Chrome/126.0.0.0 Safari/537.36\"";
    cmd += L" -H \"Accept: text/html,application/xhtml+xml,application/xml;q=0.9,"
           L"image/avif,image/webp,*/*;q=0.8\"";
    cmd += L" -H \"Accept-Language: zh-CN,zh;q=0.9,en;q=0.5\"";
    cmd += L" -H \"Upgrade-Insecure-Requests: 1\"";
    cmd += L" -H \"Sec-Fetch-Dest: document\" -H \"Sec-Fetch-Mode: navigate\"";
    cmd += L" -H \"Sec-Fetch-Site: none\" -H \"Sec-Fetch-User: ?1\"";
    cmd += L" -o \"";
    cmd += outPath;
    cmd += L"\" \"";
    cmd += url;
    cmd += L"\"";

    STARTUPINFOW si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));

    /* CreateProcessW 要可写缓冲区，拷贝一份命令行 */
    std::vector<wchar_t> cmdbuf(cmd.begin(), cmd.end());
    cmdbuf.push_back(L'\0');

    if (!CreateProcessW(nullptr, cmdbuf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &si, &pi)) {
        err = L"启动 curl.exe 失败。";
        return false;
    }
    DWORD wait = WaitForSingleObject(pi.hProcess, (DWORD)ms + 8000);
    bool timedOut = (wait == WAIT_TIMEOUT);
    if (timedOut) TerminateProcess(pi.hProcess, 1);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    /* 以前完全不看 curl 的退出码：404/403/超时之后那份"错误页 / 半页"会被当成
     * 正文写进书里，而且显示成功。现在只有正常退出（0）才去读文件。 */
    if (timedOut) {
        DeleteFileW(outPath.c_str());
        err = L"抓取超时，这一章先跳过。";
        return false;
    }
    if (code != 0) {
        DeleteFileW(outPath.c_str());
        wchar_t why[64];
        wsprintfW(why, L"%u", (unsigned)code);
        err = L"curl 抓取失败（退出码 ";
        err += why;
        err += L"）。";
        return false;
    }

    /* 读回文件内容（大小上限和 WinInet 那条路一致，防止一页过大吃内存） */
    std::string data;
    HANDLE f = CreateFileW(outPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz;
        sz.QuadPart = 0;
        if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart <= (LONGLONG)kMaxPageBytes) {
            data.resize((size_t)sz.QuadPart);
            DWORD got = 0;
            if (ReadFile(f, &data[0], (DWORD)data.size(), &got, nullptr)) data.resize(got);
            else data.clear();
        }
        CloseHandle(f);
    }
    DeleteFileW(outPath.c_str());

    if (data.empty()) {
        err = L"curl.exe 没抓到内容（网络不通，或网站要求人工验证）。";
        return false;
    }

    /* Cloudflare 的 JS 挑战页：内容拿回来了，但不是正文。
     * 触发原因几乎都是"短时间请求太密"，所以提示里直接告诉用户等一会儿，
     * 免得他以为程序坏了、反复点。 */
    if (data.find("Just a moment") != std::string::npos ||
        data.find("cf-browser-verification") != std::string::npos) {
        err = L"站点触发人机验证（Cloudflare），一般是请求太快被限流，等一两分钟再试。";
        return false;
    }

    body.swap(data);
    return true;
}

/* 取网址的"主机名"（小写），用来记住"这个站只有 curl 抓得动" */
static std::wstring HostLowerOf(const std::wstring& url)
{
    size_t p = url.find(L"://");
    if (p == std::wstring::npos) return std::wstring();
    size_t start = p + 3;
    size_t end = url.find(L'/', start);
    if (end == std::wstring::npos) end = url.size();
    std::wstring host = url.substr(start, end - start);
    size_t at = host.find(L'@');
    if (at != std::wstring::npos) host = host.substr(at + 1);
    for (size_t i = 0; i < host.size(); i++) host[i] = (wchar_t)towlower(host[i]);
    return host;
}

/* 已经确认过"WinInet 抓不动、curl 可以"的站点，下次直接走 curl，省掉两次 403 的往返。
 * 1.8.0：并发搜索会让多个线程同时查/加这张表，所以读写都上锁。 */
static std::vector<std::wstring> s_curlOnlyHosts;
static SRWLOCK s_curlHostLock = SRWLOCK_INIT;

static bool CurlOnlyHost(const std::wstring& host)
{
    bool found = false;
    AcquireSRWLockShared(&s_curlHostLock);
    for (size_t i = 0; i < s_curlOnlyHosts.size(); i++) {
        if (s_curlOnlyHosts[i] == host) { found = true; break; }
    }
    ReleaseSRWLockShared(&s_curlHostLock);
    return found;
}

/* 记一个"这个站只有 curl 抓得动"。已经记过就什么都不做（并发时两个线程会同时来记）。 */
static void CurlRememberHost(const std::wstring& host)
{
    if (host.empty()) return;
    AcquireSRWLockExclusive(&s_curlHostLock);
    bool found = false;
    for (size_t i = 0; i < s_curlOnlyHosts.size(); i++) {
        if (s_curlOnlyHosts[i] == host) { found = true; break; }
    }
    if (!found) s_curlOnlyHosts.push_back(host);
    ReleaseSRWLockExclusive(&s_curlHostLock);
}

/* 抓取期间把"在途请求数"加一（析构时减一），InetCloseAll 靠它判断能不能安全关会话。 */
struct InetActiveGuard {
    InetActiveGuard() { InterlockedIncrement(&s_inetActive); }
    ~InetActiveGuard() { InterlockedDecrement(&s_inetActive); }
};

/* 一趟抓取。direct 决定是否绕过代理。结果与错误都通过引用返回。 */
static bool FetchOnce(const std::wstring& u, bool direct, std::string& body, std::wstring& finalUrl,
                      std::wstring& err, int timeoutMs)
{
    InetActiveGuard active;
    HINTERNET inet = InetHandle(direct);
    if (!inet) { err = L"无法初始化网络组件（WinInet）。"; return false; }

    DWORD to = (DWORD)(timeoutMs > 0 ? timeoutMs : 15000);
    InternetSetOptionW(inet, INTERNET_OPTION_CONNECT_TIMEOUT, &to, sizeof(to));
    DWORD to2 = 10000;
    InternetSetOptionW(inet, INTERNET_OPTION_SEND_TIMEOUT, &to2, sizeof(to2));
    InternetSetOptionW(inet, INTERNET_OPTION_RECEIVE_TIMEOUT, &to, sizeof(to));

    HINTERNET h = InternetOpenUrlW(
        inet, u.c_str(),
        L"Accept: text/html,application/xhtml+xml,*/*\r\n"
        L"Accept-Language: zh-CN,zh;q=0.9,en;q=0.5\r\n",
        (DWORD)-1L,
        INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_KEEP_CONNECTION,
        0);
    if (!h) {
        DWORD e = GetLastError();
        wchar_t buf[192];
        /* 常见错误码翻成人话。12029 连不上 / 12007 域名解析失败 / 12002 超时
         * 是最常见的三种；其余把错误码原样给出来，方便用户搜。 */
        if (e == 12029)      err = L"连不上这个网站（连接被拒绝）。";
        else if (e == 12007) err = L"域名解析失败，检查网址是否写对、网络是否正常。";
        else if (e == 12002) err = L"请求超时（网络太慢或对方没响应）。";
        else { swprintf(buf, 192, L"打开网址失败（错误码 %u）。", (unsigned)e); err = buf; }
        return false;
    }

    /* 跟随重定向后的最终地址：拼相对链接必须用它，否则二级目录会算错 */
    wchar_t real[2048];
    DWORD rl = sizeof(real) / sizeof(real[0]);
    if (InternetQueryOptionW(h, INTERNET_OPTION_URL, real, &rl) && rl >= 2) finalUrl = real;

    /* 状态码。404 之类直接报"页面不存在"，比"抓到 0 字节"友好得多；
     * 403/429 是另一回事——服务器上有这一页，但这次不给你（机器人判定或限流），
     * 如实说清楚，用户知道等一会儿再试就行。 */
    DWORD code = 0, clen = sizeof(code);
    if (HttpQueryInfoW(h, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &code, &clen, nullptr)) {
        if (code >= 400) {
            wchar_t buf[224];
            if (code == 403) {
                lstrcpynW(buf, L"服务器拒绝了这次请求（403），通常是防采集或机器人验证。", 224);
            } else if (code == 429) {
                lstrcpynW(buf, L"服务器说请求太频繁（429 限流），等一两分钟再试。", 224);
            } else {
                swprintf(buf, 224, L"服务器返回 %u，页面不存在或已被删除。", (unsigned)code);
            }
            err = buf;
            InternetCloseHandle(h);
            return false;
        }
    }

    char tmp[8192];
    DWORD got = 0;
    while (InternetReadFile(h, tmp, sizeof(tmp), &got) && got > 0) {
        if (body.size() + got > (size_t)kMaxPageBytes) {
            err = L"这一页太大了（超过 8 MB），已中止。";
            InternetCloseHandle(h);
            return false;
        }
        body.append(tmp, got);
    }
    InternetCloseHandle(h);

    if (body.empty()) { err = L"服务器返回了空内容（可能是需要登录或跳转的页面）。"; return false; }
    return true;
}

/* ---- 自适应并发（1.9.0） ----
 * 一开始 10 页一批，全成功就往上加，失败过半就往下退，上下限 4~16。
 * 为什么要自适应：站点差异极大 —— 快的站 16 并发能跑到 0.24 秒/页，
 * 而 3 并发只剩 0.7 秒/页；另一些站 3 个并发就开始 429 / 人机验证。
 * 写死一个数字必然是"要么慢、要么被封"，不如让它自己找当前站点的天花板。 */
/* ---- 自适应并发（1.9.0） ----
 * 起始 12 页一批；失败过半就往下退（-3，最低 4），不往上爬。
 * 为什么不再往上加：实测这条线（同一台机器、同一个站）12 页一批约 0.35 秒/页，
 * 涨到 16 页一批反而变慢（0.52 秒/页，站点开始限速），再大就等着看人机验证了。
 * 所以策略是"够用就好、失败就退"，宁可少一点并发也不去撞限流。 */
static int s_batchWant = 12;
static int BatchSizeNow()
{
    /* 排障/对比用：设了 NR_FETCH_SEQ=1 就退回"一次一页"的老行为，
     * 方便现场判断"到底是并发惹的祸，还是站点自己慢"。 */
    static int seq = -1;
    if (seq < 0) seq = (GetEnvironmentVariableW(L"NR_FETCH_SEQ", nullptr, 0) > 0) ? 1 : 0;
    if (seq) return 1;
    return s_batchWant;
}
static void BatchFeedback(int okCount, int total)
{
    if (total <= 0) return;
    /* 一整批全灭：基本就是被站点挡了（403/429 或人机验证）。
     * 这时候别硬冲 —— 把并发砍到最低，并且安静一会儿（调用方看到 0 会 Sleep）。 */
    if (okCount == 0) { s_batchWant = 4; return; }
    if (okCount * 2 < total) s_batchWant = (s_batchWant > 6) ? (s_batchWant - 3) : 4;
}

/* 等子进程结束，同时"顺手刷一下界面"。
 * 为什么要这样：一并发就是 12 页、一批最坏 4~6 秒，直接 WaitForSingleObject 死等，
 * 用户拖窗口/切主题时就显示"未响应"。这里每 100 ms 醒一次，只调 UpdateWindow
 * 把重画消息处理掉（不派发任何输入消息 —— 在下载的调用栈里重入"打开另一本书"
 * 会很难收场），既保持界面在动，又不引入新的重入风险。 */
static bool WaitBatchWithPaint(HANDLE hProcess, DWORD totalMs)
{
    /* 这里刻意不去引 g_hMain：srctest 那类命令行工具也链接这个文件，
     * 但没有主窗口。按类名找一次、缓存起来即可（工具版自然是 nullptr）。 */
    static HWND s_paintWnd = nullptr;
    const DWORD start = GetTickCount();
    for (;;) {
        DWORD left = totalMs - (GetTickCount() - start);
        if ((int)left <= 0) return false;
        DWORD r = WaitForSingleObject(hProcess, left > 100 ? 100 : left);
        if (r == WAIT_OBJECT_0) return true;
        if (!s_paintWnd || !IsWindow(s_paintWnd)) s_paintWnd = FindWindowW(L"NRMain", nullptr);
        if (s_paintWnd) UpdateWindow(s_paintWnd);
    }
}

/* ---- 一批网址一次性并发抓（1.9.0 提速） ----
 * 为什么值得单独做一条通道：curl.exe 每启动一次要 40~80 ms，再叠上 DNS、TLS、
 * 等首字节，单页常常 0.6~1.2 秒；抓一本一千章的书就是二十分钟。
 * 把 6 个网址塞进**同一次** curl 调用（--parallel --parallel-max 6），
 * 进程只起一次、连接和 DNS 都复用，这些等待就重叠起来了。
 * 每个网址单独 -o 到自己的临时文件：并发下载时输出是交错的，
 * 全部走 stdout 会几页粘在一起，分不清谁是谁。
 * 这里只负责"能抓多少算多少"：失败的页由调用方（FetchPagesParallel）
 * 退回逐页抓，兜底逻辑一点没变。 */
static bool FetchBatchCurl(const std::vector<std::wstring>& urls,
                           std::vector<std::string>& bodies,
                           std::vector<char>& oks, int timeoutMs, std::wstring& err)
{
    bodies.assign(urls.size(), std::string());
    oks.assign(urls.size(), 0);
    if (urls.empty()) return true;

    wchar_t curl[MAX_PATH] = {0};
    if (SearchPathW(nullptr, L"curl.exe", nullptr, MAX_PATH, curl, nullptr) == 0) {
        err = L"系统里找不到 curl.exe（Windows 10 1803 以后自带）。";
        return false;
    }

    wchar_t tmpDir[MAX_PATH] = {0};
    GetTempPathW(MAX_PATH, tmpDir);
    std::wstring dir = std::wstring(tmpDir) + L"NovelReaderCurl";
    CreateDirectoryW(dir.c_str(), nullptr);

    /* 临时文件名要唯一：抓整本与"多书源并发搜索"可能同时在跑，
     * 只用 GetTickCount 命名会撞名，一个线程删掉另一个正在读的文件。 */
    static LONG s_batchSeq = 0;
    const LONG seq = InterlockedIncrement(&s_batchSeq);
    const unsigned tick = (unsigned)GetTickCount();
    const unsigned tid = (unsigned)(GetCurrentThreadId() & 0xFFFF);

    const int ms = timeoutMs > 0 ? timeoutMs : 15000;
    wchar_t num[16];

    std::wstring cmd = L"\"";
    cmd += curl;
    /* -f（--fail）：HTTP >=400 时让 curl 直接报错并且**不写文件**。
     * 这一条是并发通道必须的 —— 403/429 的响应体是一张错误页，
     * 不判状态就会被当成正文，几页错误页混进书里比抓不到更难发现。 */
    cmd += L"\" -s -f -L --compressed --parallel --parallel-max ";
    /* 并发数就取这一批的页数：调用方已经按批切好了 */
    swprintf(num, 16, L"%d", (int)urls.size());
    cmd += num;
    cmd += L" --max-time ";
    swprintf(num, 16, L"%d", (ms + 999) / 1000);
    cmd += num;
    /* --retry：把一个进程内的瞬时失败就地重试掉，比让上层退回逐页抓便宜得多 */
    cmd += L" --retry 2 --retry-delay 1";
    cmd += L" -A \"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
           L"(KHTML, like Gecko) Chrome/126.0.0.0 Safari/537.36\"";
    cmd += L" -H \"Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8\"";
    cmd += L" -H \"Accept-Language: zh-CN,zh;q=0.9,en;q=0.5\"";

    /* 只把合法的网址排进去；非法的那几页保持 oks=0，交给后面的逐页兜底去报错。
     * 安全问题同 FetchOnceCurl：URL 是不可信数据，含引号/换行直接拒绝。 */
    std::vector<size_t> accepted;
    std::vector<std::wstring> outPaths;
    for (size_t i = 0; i < urls.size(); i++) {
        const std::wstring& u = urls[i];
        if (u.find_first_of(L"\"\r\n") != std::wstring::npos) continue;
        if (u.compare(0, 7, L"http://") != 0 && u.compare(0, 8, L"https://") != 0) continue;
        wchar_t name[96];
        swprintf(name, 96, L"\\b%08x_%04x_%08x_%03x.html", tick, tid, (unsigned)seq, (unsigned)i);
        std::wstring out = dir + name;
        outPaths.push_back(out);
        accepted.push_back(i);
        cmd += L" -o \"";
        cmd += out;
        cmd += L"\" \"";
        cmd += u;
        cmd += L"\"";
    }
    if (accepted.empty()) {
        err = L"这一批网址都不是 http(s)，跳过。";
        return false;
    }

    STARTUPINFOW si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));

    std::vector<wchar_t> cmdbuf(cmd.begin(), cmd.end());
    cmdbuf.push_back(L'\0');
    if (!CreateProcessW(nullptr, cmdbuf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &si, &pi)) {
        err = L"启动 curl.exe 失败。";
        return false;
    }
    /* 并发下载时 curl 要等最慢的那一页，所以等待时间按"单页超时 + 余量"给够 */
    WaitBatchWithPaint(pi.hProcess, (DWORD)ms + 15000);
    TerminateProcess(pi.hProcess, 0);      /* 已经结束时返回 FALSE，无害 */
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    /* 逐个读回：非空、且不是 Cloudflare 挑战页，才算抓到 */
    for (size_t k = 0; k < accepted.size(); k++) {
        const size_t idx = accepted[k];
        const std::wstring& out = outPaths[k];
        HANDLE f = CreateFileW(out.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz;
            sz.QuadPart = 0;
            if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart <= (LONGLONG)kMaxPageBytes) {
                std::string data;
                data.resize((size_t)sz.QuadPart);
                DWORD got = 0;
                if (ReadFile(f, &data[0], (DWORD)data.size(), &got, nullptr)) data.resize(got);
                else data.clear();
                if (!data.empty() &&
                    data.find("Just a moment") == std::string::npos &&
                    data.find("cf-browser-verification") == std::string::npos) {
                    bodies[idx].swap(data);
                    oks[idx] = 1;
                }
            }
            CloseHandle(f);
        }
        DeleteFileW(out.c_str());
    }
    return true;
}


/* 抓一个网址的响应体。见 web.h 的说明。
 * 策略：已知只有 curl 抓得动的站点直接走 curl；其余先按系统代理设置试一次 WinInet，
 * 失败再强制直连试一次，两条都失败再用系统 curl.exe 兜底（Cloudflare 那类 TLS 指纹拦截）。
 * 为什么不在失败后清空 body 接着用：body 里可能已经有半页数据，
 * 直连重试必须从干净的字符串开始，否则会把两页的内容拼在一起。 */
bool WebFetchUrl(const std::wstring& url, std::string& body, std::wstring& finalUrl,
                 std::wstring& err, int timeoutMs)
{
    body.clear();
    finalUrl = url;
    err.clear();

    std::wstring u = TrimW(url);
    if (!WebIsUrl(u)) { err = L"网址必须以 http:// 或 https:// 开头。"; return false; }

    /* 之前踩过坑的站点：直接用 curl，省掉两次注定 403 的往返（抓整本时这点开销很可观） */
    std::wstring host = HostLowerOf(u);
    if (!host.empty() && CurlOnlyHost(host)) {
        std::string bc;
        std::wstring fc = u, ec;
        if (FetchOnceCurl(u, bc, fc, ec, timeoutMs)) {
            body.swap(bc);
            finalUrl = fc;
            return true;
        }
    }

    std::wstring e1;
    if (FetchOnce(u, false, body, finalUrl, e1, timeoutMs)) return true;

    /* 被反爬挡下（403/429）时，直连重试几乎必然还是同样的结果，
     * 少发一次请求对站点、对我们都更友好 —— 直接跳到最后那道 curl。 */
    const bool blocked = (e1.find(L"403") != std::wstring::npos || e1.find(L"429") != std::wstring::npos);

    /* 直连重试：代理失败时体面兜底（内网地址、本机测试服务都靠这条路） */
    std::string body2;
    std::wstring final2 = u, e2;
    if (!blocked) {
        if (FetchOnce(u, true, body2, final2, e2, timeoutMs)) {
            body.swap(body2);
            finalUrl = final2;
            err.clear();
            return true;
        }
    }

    /* 最后一道：系统 curl.exe。成功就记住这个站，后面每一页都直接走它 */
    std::string body3;
    std::wstring final3 = u, e3;
    if (FetchOnceCurl(u, body3, final3, e3, timeoutMs)) {
        body.swap(body3);
        finalUrl = final3;
        err.clear();
        if (CurlOnlyHost(host) == false) CurlRememberHost(host);
        return true;
    }

    /* curl 也被挡：说明这个站的 WinInet 那条路一定不通，记住它，
     * 下次直接走 curl，不再浪费两次请求（限流的环境下这很关键）。 */
    if (blocked) CurlRememberHost(host);

    body.clear();
    err = e1;
    if (!e2.empty() && e2 != e1) { err += L"（直连也失败："; err += e2; err += L"）"; }
    if (!e3.empty()) { err += L"（curl 备份通道："; err += e3; err += L"）"; }
    return false;
}
/* 一批页面并发抓取（1.9.0）。
 * 顺序是"先并发、后逐页兜底"：
 *   1. FetchBatchCurl 一次 curl 并发打出去，能拿到的直接记下来；
 *   2. 没拿到的几页再走 WebFetchUrl 逐页重试（它内部还是
 *      系统代理 → 直连 → curl 三道，一本 6 页的批里通常只有 0 页走到这里）。
 * 为什么不用 std::thread 自己开线程并发：WinInet 的会话句柄是进程级的
 * （见上面 InetHandle 的注释），多线程同时用同一个句柄行为没有保证；
 * 而 curl 是独立进程，天然隔离。换句话说：加速交给 curl，兜底留给单线程老路。 */
static void FetchPagesParallel(const std::vector<std::wstring>& urls,
                               std::vector<std::string>& bodies,
                               std::vector<std::wstring>& finals,
                               std::vector<char>& oks)
{
    const size_t n = urls.size();
    bodies.assign(n, std::string());
    finals = urls;
    oks.assign(n, 0);
    if (n == 0) return;

    /* 两轮并发：第一轮失败的页大概率是瞬时抖动（连接被重置、站点抖一下），
     * 立刻再并发打一轮，成本几乎为零；两轮都不行才退回逐页单线程。
     * 这一轮很关键：单页重试要 2 秒起步，而并发重试是"搭便车"的。 */
    for (int round = 0; round < 2 && n > 1; round++) {
        std::vector<std::wstring> retryUrls;
        std::vector<size_t> retryIdx;
        for (size_t i = 0; i < n; i++) {
            if (!oks[i]) { retryUrls.push_back(urls[i]); retryIdx.push_back(i); }
        }
        if (retryUrls.empty()) break;

        std::vector<std::string> rb;
        std::vector<char> rok;
        std::wstring ignore;
        FetchBatchCurl(retryUrls, rb, rok, 15000, ignore);
        for (size_t k = 0; k < retryIdx.size(); k++) {
            if (rok[k]) { bodies[retryIdx[k]].swap(rb[k]); oks[retryIdx[k]] = 1; }
        }
    }

    for (size_t i = 0; i < n; i++) {
        if (oks[i]) continue;
        std::string b;
        std::wstring base = urls[i], e;
        if (WebFetchUrl(urls[i], b, base, e)) {
            bodies[i].swap(b);
            finals[i] = base;
            oks[i] = 1;
        }
    }
}


/* 清理一章的正文：去掉与章节标题重复的首行，以及"上一章/下一章/目录"这类导航行。
 * 为什么必须去掉标题重复行：网页的 <h1>第1章 xxx</h1> 会和目录里的链接文字一模一样，
 * 两行连续出现就会被分章逻辑各认成一章 —— 用户会看到"每章都出现两次"的目录。
 * 导航行同理：它们是页面装饰，混进正文会让阅读和搜索都很碍眼。 */
static std::wstring CleanChapterBody(const std::wstring& body, const std::wstring& title)
{
    std::vector<std::wstring> lines;
    size_t i = 0;
    while (i <= body.size()) {
        size_t j = body.find(L'\n', i);
        if (j == std::wstring::npos) j = body.size();
        lines.push_back(body.substr(i, j - i));
        if (j == body.size()) break;
        i = j + 1;
    }

    /* 导航行白名单：整行只有这些字就直接丢 */
    const wchar_t* junk[] = { L"上一章", L"下一章", L"上一页", L"下一页", L"目录", L"返回目录",
                              L"章节目录", L"加入书签", L"投推荐票", L"返回列表", L"上一节",
                              L"下一节", L"回目录", L"首页", L"上一章 下一章" };
    const int junkN = 15;

    std::wstring out;
    bool first = true;
    for (size_t k = 0; k < lines.size(); k++) {
        std::wstring line = TrimW(lines[k]);
        if (line.empty()) {
            if (!out.empty() && out[out.size() - 1] != L'\n') out += L'\n';
            continue;
        }
        /* 导航/装饰行先判掉，而且**不能因此消耗掉 first 标志**：
         * 真实现场是 <div class="nav">目录</div> 出现在 <h1> 之前，
         * 如果先判标题重复，第一行是"目录"、second 行才是 <h1>，
         * 结果重复的章节标题就被保留下来了（用户看到目录里每章出现两次）。 */
        bool isJunk = false;
        for (int q = 0; q < junkN; q++) {
            if (line == junk[q]) { isJunk = true; break; }
        }
        if (isJunk) continue;

        /* 第一条真正的内容行如果是页面标题（与章节名相同或包含它），跳过 */
        if (first) {
            if (line == title) { continue; }
            if (line.size() <= title.size() + 8 && line.find(title) != std::wstring::npos) { continue; }
            first = false;
        }
        out += line;
        out += L'\n';
    }
    return TrimW(out);
}
/* ---------------- 缓存文件 ---------------- */

/* 把书名变成合法文件名：去掉 \ / : * ? " < > | 和控制字符，压掉连续空格，
 * 太长就截断（Windows 单段文件名上限 255，这里留足余量）。 */
static std::wstring SanitizeFileName(const std::wstring& in)
{
    std::wstring out;
    for (size_t i = 0; i < in.size() && out.size() < 100; i++) {
        wchar_t c = in[i];
        if (c < 32) continue;
        if (c == L'\\' || c == L'/' || c == L':' || c == L'*' || c == L'?' ||
            c == L'"' || c == L'<' || c == L'>' || c == L'|') continue;
        if (c == L' ' && !out.empty() && out[out.size() - 1] == L' ') continue;
        out += c;
    }
    out = TrimW(out);
    /* 结尾的点和空格在 Windows 上是非法的（"abc." 会被截断），一并去掉 */
    while (!out.empty() && (out[out.size() - 1] == L'.' || out[out.size() - 1] == L' ')) out.erase(out.size() - 1);
    if (out.empty()) out = L"网页小说";
    return out;
}

/* 缓存目录：%LOCALAPPDATA%\NovelReader\web。用 LocalAppData 而不是 exe 目录，
 * 是因为 exe 可能放在 Program Files（不可写）。目录不存在就创建。 */
static std::wstring WebCacheDir()
{
    std::wstring dir;
    wchar_t buf[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) dir = buf;
    else dir = L".";
    /* 两级目录都要建：CreateDirectoryW 不会自动创建父目录，
     * 第一次运行时 %LOCALAPPDATA%\NovelReader 还不存在，
     * 直接建 ...\NovelReader\web 会失败（这就是"抓到了内容但写文件失败"的根因）。 */
    std::wstring base = dir + L"\\NovelReader";
    CreateDirectoryW(base.c_str(), nullptr);           /* 已存在会返回 FALSE，无所谓 */
    dir = base + L"\\web";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

std::wstring WebCachePath(const std::wstring& title)
{
    std::wstring dir = WebCacheDir();
    std::wstring name = SanitizeFileName(title.empty() ? std::wstring(L"网页小说") : title);
    return dir + L"\\" + name + L".txt";
}

/* ---------------- 抓整本书 ---------------- */

/* 主流程。参数含义见 web.h。返回 false 时 err 一定有内容。
 * 每一步失败都会**带上"抓到第几章"的上下文**：用户看到"第 47 章抓取失败"比看到
 * "网络错误"有用得多（可以手动补那几章）。 */
bool WebFetchBook(const std::wstring& url, std::wstring& text, std::wstring& title,
                  std::wstring& err, WebProgressFn progress, void* ctx)
{
    text.clear();
    title.clear();
    err.clear();

    if (!WebIsUrl(url)) { err = L"这不像一个网址（要以 http:// 或 https:// 开头）。"; return false; }

    /* 1) 目录页 */
    std::string body;
    std::wstring base = url, e1;
    if (progress && !progress(ctx, 0, 0, L"正在打开目录页…")) { err = L"已取消。"; return false; }
    if (!WebFetchUrl(url, body, base, e1)) { err = std::wstring(L"打不开目录页：") + e1; return false; }

    std::wstring html = BytesToText(body);      /* 与打开本地文件同一套编码判定 */
    std::wstring pageTitle = ExtractTitle(html);
    body.clear();
    body.shrink_to_fit();

    /* 2) 找章节链接 */
    std::vector<RawLink> all;
    ExtractLinks(html, base, all);
    std::vector<RawLink> chapters;
    FilterChapters(all, base, chapters);

    bool single = chapters.size() < 2;      /* 少于两章就当单页小说 */
    if (single) {
        /* 单页：把目录页本身当全书。很多"某某小说最新章节"页就是一章一页，
         * 用户直接贴章节页也能读。 */
        text = FormatHtmlToText(html);
        if (TrimW(text).empty()) { err = L"这一页里没找到正文（可能是需要登录、或者是纯 JS 渲染的页面）。"; return false; }
        title = pageTitle.empty() ? std::wstring(L"网页小说") : pageTitle;
        html.clear();
        if (progress) progress(ctx, 1, 1, L"已抓取这一页");
        return true;
    }

    /* 3) 逐章抓（1.9.0 起按批 6 页并发，说明见 WebSourceFetchBookEx 里同样的循环） */
    int total = (int)chapters.size();
    int done = 0, errInARow = 0;
    int i = 0;
    int kBatch = BatchSizeNow();
    bool stopped = false;
    while (i < total && !stopped) {
        if (text.size() > kMaxTotalChars) {
            /* 超上限就停，但已经抓到的部分照样给用户（比报错丢掉全书好） */
            err.clear();
            break;
        }
        int cnt = total - i;
        if (cnt > kBatch) cnt = kBatch;

        if (progress) {
            wchar_t m[256];
            swprintf(m, 256, L"正在抓 %d/%d：%s", i + 1, total, chapters[i].text.c_str());
            if (!progress(ctx, done, total, m)) { err = L"已取消，已抓到的部分仍然保留。"; break; }
        }

        std::vector<std::wstring> urls;
        urls.reserve((size_t)cnt);
        for (int k = 0; k < cnt; k++) urls.push_back(chapters[i + k].url);

        std::vector<std::string> bodies;
        std::vector<std::wstring> finals;
        std::vector<char> oks;
        FetchPagesParallel(urls, bodies, finals, oks);

        int okCount = 0;
        for (int k = 0; k < cnt; k++) if (oks[k]) okCount++;
        BatchFeedback(okCount, cnt);
        NrTrace(L"BATCH size=%d ok=%d next=%d", cnt, okCount, s_batchWant);
        /* 整批全灭先歇一下：这时候继续冲只会让站点把 IP 记得更牢 */
        if (okCount == 0) Sleep(1500);

        for (int k = 0; k < cnt; k++) {
            if (text.size() > kMaxTotalChars) { stopped = true; break; }
            if (!oks[k]) {
                errInARow++;
                if (errInARow >= kMaxErrInARow) {
                    err = std::wstring(L"连续 ") + std::to_wstring(kMaxErrInARow) + L" 章抓取失败，已停止。";
                    stopped = true;
                    break;
                }
                continue;               /* 单章失败跳过，尽量把书抓完 */
            }
            errInARow = 0;

            std::wstring chtml = BytesToText(bodies[k]);
            std::wstring ctext = FormatHtmlToText(chtml);
            chtml.clear();

            /* 章节标题单独占一行：这样 BookLoad 的"第 N 章"规则能认出章，
             * 目录、上下章跳转、进度百分比全都自动正确。 */
            text += chapters[i + k].text;
            text += L"\n";
            text += CleanChapterBody(ctext, chapters[i + k].text);
            text += L"\n\n";
            done++;
            if (progress) progress(ctx, done, total, L"");
        }

        i += cnt;
        kBatch = BatchSizeNow();
        if (!stopped && i < total) Sleep(80);
    }

    if (TrimW(text).empty()) {
        err = L"目录页里找到了章节链接，但正文都没抓到（可能需要登录或正文由 JS 加载）。";
        return false;
    }

    InetCloseAll();     /* 抓完就关掉网络会话，下次抓书重建（也避免占着连接不放） */

    /* 书名：优先网页标题（去掉站名后缀），没有就用第一章的名字 */
    title = pageTitle.empty() ? chapters[0].text : pageTitle;
    if (title.size() > 60) title = title.substr(0, 60);
    return true;
}


/* ================= 书源引擎：按规则抓网页 =================
 * 书源由五条规则拼成（字段含义见 source.h）：
 *   search    搜索网址模板（{kw} 是关键词）
 *   listRe    结果页正则：第 1 组网址、第 2 组书名、第 3 组（可选）简介
 *   tocStart  目录容器起点（普通子串，先把页面切小再跑目录正则）
 *   tocRe     目录正则：第 1 组网址、第 2 组章节名
 *   contentRe 正文正则：第 1 组正文 HTML
 *
 * 为什么用正则：程序里没有 HTML DOM，而 <regex> 是 C++ 标准库自带的，
 * 加进来不增加任何体积；"抠链接、抠正文容器"这种固定形状的需求一条正则就够，
 * 用户还能从别处抄规则来改成自己的。
 *
 * 两条容错原则：
 *   1) 规则留空不是错，只是退化成通用做法（链接全收 / 整页剥文本）。
 *      这样用户填一半也能用，而不是直接报错。
 *   2) 目录正则匹配出来的名字如果全都不像章节（站点用的是"1""楔子"这类），
 *      就全收，不要因为过滤把整本清空。
 */

/* 把宽字符串按 UTF-8 做百分号编码（RFC 3986 的"非保留字符之外全部转义"）。
 * 为什么必须自己转：WideCharToMultiByte 只做编码转换，不做 URL 转义，
 * 中文关键词直接拼进网址会被服务器当成非法请求；而 URLMON 的
 * UrlEscapeW 会把 "/" ":" 也转义掉，用作查询参数同样不合适。
 * 规则：字母、数字、'-' '_' '.' '~' 原样保留，其余每字节写成 %XX（大写十六进制）。 */
static std::wstring UrlEncodeU8(const std::wstring& s)
{
    if (s.empty()) return std::wstring();

    /* 先宽 → UTF-8 字节流 */
    int need = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    if (need <= 0) return std::wstring();
    std::string u8((size_t)need, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &u8[0], need, nullptr, nullptr);

    static const wchar_t* hex = L"0123456789ABCDEF";
    std::wstring out;
    out.reserve(u8.size() * 3);
    for (size_t i = 0; i < u8.size(); i++) {
        unsigned char c = (unsigned char)u8[i];
        bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (keep) {
            out.push_back((wchar_t)c);
        } else {
            out.push_back(L'%');
            out.push_back(hex[(c >> 4) & 0x0F]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out;
}

/* 逐行去掉首尾空白。网页正文习惯用 &nbsp; 缩进，解出来是 U+00A0（不换行空格）
 * 或全角空格 U+3000，普通 trim 去不掉，这里三种一起处理。 */
static std::wstring SourceCleanParagraphs(const std::wstring& t)
{
    std::wstring out;
    size_t i = 0;
    while (i <= t.size()) {
        size_t j = t.find(L'\n', i);
        if (j == std::wstring::npos) j = t.size();
        size_t a = i, b = j;
        while (a < b && (t[a] == L' ' || t[a] == L'\t' || t[a] == (wchar_t)0x00A0 || t[a] == (wchar_t)0x3000)) a++;
        while (b > a && (t[b - 1] == L' ' || t[b - 1] == L'\t' || t[b - 1] == (wchar_t)0x00A0 || t[b - 1] == (wchar_t)0x3000)) b--;
        if (b > a) {
            if (!out.empty()) out += L'\n';
            out.append(t, a, b - a);
        }
        if (j >= t.size()) break;
        i = j + 1;
    }
    return out;
}

/* 跑一条正则，把所有匹配的各组内容收进 out（out[i][0] 是整段匹配）。
 * 返回 false 表示正则本身写错了 —— 这种错要让用户看到，而不是静默返回零条。
 * maxHits 是护栏：目录页可能匹配上万次（推荐位也算），不收口会吃光内存。 */
static bool RegexFindAll(const std::wstring& text, const std::wstring& pattern,
                         std::vector<std::vector<std::wstring> >& out, std::wstring& err,
                         size_t maxHits)
{
    out.clear();
    if (pattern.empty()) return true;

    try {
        std::wregex re(pattern, std::regex::ECMAScript | std::regex::optimize);
        std::wsregex_iterator it(text.begin(), text.end(), re);
        std::wsregex_iterator end;
        for (; it != end; ++it) {
            const std::wsmatch& m = *it;
            std::vector<std::wstring> groups;
            groups.reserve(m.size());
            for (size_t i = 0; i < m.size(); i++) groups.push_back(m[i].str());
            out.push_back(groups);
            /* 空匹配会让迭代器原地打转，必须手动跳出 */
            if (m.length(0) == 0) break;
            if (out.size() >= maxHits) break;
        }
    } catch (const std::regex_error&) {
        err = L"书源里的正则写得不对（括号不配对或转义有误），检查一下规则。";
        return false;
    }
    return true;
}

/* 按正文正则抠出正文容器，再剥成纯文本。抠不到返回空串，由调用方决定怎么兜底。 */
static std::wstring TextFromContentRule(const std::wstring& html, const std::wstring& pattern)
{
    std::vector<std::vector<std::wstring> > ms;
    std::wstring e;
    if (!RegexFindAll(html, pattern, ms, e, 4)) return std::wstring();
    if (ms.empty() || ms[0].size() < 2 || ms[0][1].empty()) return std::wstring();
    return SourceCleanParagraphs(FormatHtmlToText(ms[0][1]));
}

bool WebSourceSearchEx(const BookSource& src, const std::wstring& keyword,
                       std::vector<WebBookHit>& out, std::wstring& err, int timeoutMs)
{
    out.clear();
    err.clear();

    std::wstring kw = TrimW(keyword);
    if (kw.empty()) { err = L"请先在搜索框里输入书名或作者。"; return false; }

    std::wstring tmpl = TrimW(src.search);
    if (tmpl.empty()) {
        err = L"这个书源没有配搜索网址，只能用「文件 → 打开网页小说」贴书籍页网址。";
        return false;
    }

    /* 关键词要做 UTF-8 百分号编码：中文关键词直接拼进网址，服务器会当成乱码 */
    std::wstring enc = UrlEncodeU8(kw);
    std::wstring url;
    size_t ph = tmpl.find(L"{kw}");
    if (ph != std::wstring::npos) url = tmpl.substr(0, ph) + enc + tmpl.substr(ph + 4);
    else url = tmpl + enc;      /* 忘了写 {kw} 就追加在末尾，不至于完全不能用 */

    std::string body;
    std::wstring base = url, e1;
    if (!WebFetchUrl(url, body, base, e1, timeoutMs)) {
        err = std::wstring(L"连不上这个书源：") + e1;
        return false;
    }
    std::wstring html = BytesToText(body);
    body.clear();
    body.shrink_to_fit();

    if (TrimW(src.listRe).empty()) {
        /* 没写结果页规则：把页面里的链接都当候选。
         * 够用在"搜索结果就是一串书名链接"的站上，长了不像书名的跳过。 */
        std::vector<RawLink> links;
        ExtractLinks(html, base, links);
        for (size_t i = 0; i < links.size(); i++) {
            std::wstring t = TrimW(LinkTextToPlain(links[i].text));
            if (t.empty() || t.size() > 40) continue;
            WebBookHit h;
            h.title = t;
            h.url = links[i].url;
            out.push_back(h);
            if (out.size() >= 50) break;
        }
    } else {
        std::vector<std::vector<std::wstring> > ms;
        if (!RegexFindAll(html, src.listRe, ms, err, 200)) return false;
        for (size_t i = 0; i < ms.size(); i++) {
            if (ms[i].size() < 3) continue;                 /* 至少要有"网址 + 书名"两组 */
            std::wstring href = TrimW(ms[i][1]);
            std::wstring t = CleanBookTitle(LinkTextToPlain(ms[i][2]));
            if (href.empty() || t.empty()) continue;
            std::wstring abs = UrlResolve(base, href);
            if (abs.empty()) continue;

            WebBookHit h;
            h.title = t.size() > 40 ? t.substr(0, 40) : t;
            h.url = abs;
            if (ms[i].size() > 3 && !ms[i][3].empty()) {
                std::wstring d = TrimW(LinkTextToPlain(ms[i][3]));
                if (d.size() > 60) { d.resize(60); d += L"…"; }
                h.desc = d;
            }
            /* 同一本书在结果页里可能出现两次（列表 + 推荐位），只留第一条 */
            bool dup = false;
            for (size_t k = 0; k < out.size(); k++) {
                if (out[k].url == abs) { dup = true; break; }
            }
            if (!dup) out.push_back(h);
        }
    }

    if (out.empty()) {
        err = L"这个书源没搜到结果。换个书名试试，或者在「书源管理」里检查它的规则。";
        return false;
    }
    InetCloseAll();     /* 搜完放掉网络会话，抓书时会重建 */
    return true;
}

/* ---------------- 站点专用适配：全本小说网（quanben.io） ----------------
 * 为什么这里必须开特例：这个站的目录页（/n/<书名>/list.html）默认只渲染
 * "前 24 章 + 最后 14 章"，完整目录要用户点「展开完整列表」，由页面里的 JS
 * 再发一段 JSONP：
 *     /index.php?c=book&a=list.jsonp&callback=<cb>&book_id=<id>&b=<b>
 * 这三个参数都不是"五条正则"能得来的：
 *   - cb 是每次加载都随机生成的 6 位十六进制（页面里 callback='eaf135'）；
 *   - book_id 藏在 onclick="load_more('1389')" 里；
 *   - b 不是标准 base64，而是站点自己的混淆：把 cb 每个字符换成
 *     "staticchars 里往后挪 3 位"的那个字符，再左右各塞一个随机字符。
 * 而且这段 JSONP 还要求带上一次请求的 Cookie 和 Referer，否则只会回
 * "参数错误！N"。所以这里直接用 curl 跑两趟（两趟共享一个 cookie 罐），
 * 把目录 HTML 掏出来；后面的正文抓取仍然走通用流程。 */

/* 站点混淆用的字符表（顺序不能改，改了 b 就算错） */
static const wchar_t* kQbStatic =
    L"PXhw7UT1B0a9kQDKZsjIASmOezxYG4CHo5Jyfg2b8FLpEvRr3WtVnlqMidu6cN";

/* 把 cb 按站点规则混淆成 b：每个字符 → (原字符在表里往后 3 位)，左右各补一个 'P'。
 * 补的那两个字符是"噪声"，服务端会跳过；用固定字符就够了。 */
static std::wstring QbToken(const std::wstring& cb)
{
    std::wstring tbl(kQbStatic);
    const int n = (int)tbl.size();
    std::wstring out;
    for (size_t i = 0; i < cb.size(); i++) {
        wchar_t c = cb[i];
        size_t pos = tbl.find(c);
        wchar_t enc = (pos == std::wstring::npos) ? c : tbl[(pos + 3) % (size_t)n];
        out += L'P';
        out += enc;
        out += L'P';
    }
    return out;
}

/* 从章节网址里取章节序号：`/n/fanrenxiuxianzhuan/2431.html` → 2431。
 * 取不到（不是数字章节页）返回 0 —— 调用方用它把"目录/首页/上一章"这类链接挡掉。 */
static int QbChapterNo(const std::wstring& url)
{
    size_t dot = url.rfind(L".html");
    if (dot == std::wstring::npos) return 0;
    size_t slash = url.rfind(L'/', dot);
    size_t b = (slash == std::wstring::npos) ? 0 : slash + 1;
    if (b >= dot) return 0;
    int v = 0;
    for (size_t i = b; i < dot; i++) {
        if (url[i] < L'0' || url[i] > L'9') return 0;
        if (v > 100000000) return 0;   /* 位数离谱，当作异常数据 */
        v = v * 10 + (int)(url[i] - L'0');
    }
    return v;
}

/* 用 curl 抓一次，带 cookie 罐和 Referer（这两样是 JSONP 能过的前提）。
 * 其余请求头与 FetchOnceCurl 保持一致。 */
static bool QbCurl(const std::wstring& url, const std::wstring& jar, const std::wstring& referer,
                   std::string& body, std::wstring& err)
{
    body.clear();
    wchar_t curl[MAX_PATH] = { 0 };
    if (SearchPathW(nullptr, L"curl.exe", nullptr, MAX_PATH, curl, nullptr) == 0) {
        err = L"系统里找不到 curl.exe（Windows 10 1803 以后自带）。";
        return false;
    }
    if (url.find_first_of(L"\"\r\n") != std::wstring::npos) {
        err = L"网址里含有引号或换行，出于安全考虑拒绝抓取。";
        return false;
    }

    wchar_t tmpDir[MAX_PATH] = { 0 };
    GetTempPathW(MAX_PATH, tmpDir);
    std::wstring dir = std::wstring(tmpDir) + L"NovelReaderCurl";
    CreateDirectoryW(dir.c_str(), nullptr);
    static LONG s_qbSeq = 0;
    LONG seq = InterlockedIncrement(&s_qbSeq);
    wchar_t name[80];
    swprintf(name, 80, L"\\q%08x_%04x_%08x.html", (unsigned)GetTickCount(),
             (unsigned)(GetCurrentThreadId() & 0xFFFF), (unsigned)seq);
    std::wstring outPath = dir + name;

    std::wstring cmd = L"\"";
    cmd += curl;
    cmd += L"\" -s -L --compressed --max-time 25 -A \"Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
           L"AppleWebKit/537.36 (KHTML, like Gecko) Chrome/126.0.0.0 Safari/537.36\"";
    cmd += L" -H \"Accept-Language: zh-CN,zh;q=0.9,en;q=0.5\"";
    if (!jar.empty()) {
        cmd += L" -b \"";
        cmd += jar;
        cmd += L"\" -c \"";
        cmd += jar;
        cmd += L"\"";
    }
    if (!referer.empty()) {
        cmd += L" -e \"";
        cmd += referer;
        cmd += L"\"";
    }
    cmd += L" -o \"";
    cmd += outPath;
    cmd += L"\" \"";
    cmd += url;
    cmd += L"\"";

    STARTUPINFOW si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    std::vector<wchar_t> cmdbuf(cmd.begin(), cmd.end());
    cmdbuf.push_back(L'\0');
    if (!CreateProcessW(nullptr, cmdbuf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &si, &pi)) {
        err = L"启动 curl.exe 失败。";
        return false;
    }
    DWORD wait = WaitForSingleObject(pi.hProcess, 33000);
    bool timedOut = (wait == WAIT_TIMEOUT);
    if (timedOut) TerminateProcess(pi.hProcess, 1);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (timedOut || code != 0) {
        DeleteFileW(outPath.c_str());
        err = L"抓目录时网络不给力（curl 退出码异常），可以先重试一次。";
        return false;
    }

    HANDLE f = CreateFileW(outPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) { err = L"读不到抓下来的临时文件。"; return false; }
    LARGE_INTEGER sz;
    sz.QuadPart = 0;
    if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart <= (LONGLONG)kMaxPageBytes) {
        body.resize((size_t)sz.QuadPart);
        DWORD got = 0;
        if (ReadFile(f, &body[0], (DWORD)body.size(), &got, nullptr)) body.resize(got);
    }
    CloseHandle(f);
    DeleteFileW(outPath.c_str());
    if (body.empty()) { err = L"抓下来的内容是空的。"; return false; }
    return true;
}

/* 解开 JSON 字符串里的转义：\" \\ \/ \b \f \n \r \t 以及 \uXXXX。
 * 章节列表是一整段 HTML 塞在 JSON 字符串里，不先解开，正则一条都匹配不到。 */
static std::wstring QbJsonUnescape(const std::wstring& s)
{
    std::wstring out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        wchar_t c = s[i];
        if (c != L'\\' || i + 1 >= s.size()) { out += c; continue; }
        wchar_t e = s[++i];
        switch (e) {
        case L'n': out += L'\n'; break;
        case L'r': out += L'\r'; break;
        case L't': out += L'\t'; break;
        case L'b': out += L'\b'; break;
        case L'f': out += L'\f'; break;
        case L'u': {
            if (i + 4 < s.size()) {
                wchar_t hex[5] = { s[i + 1], s[i + 2], s[i + 3], s[i + 4], 0 };
                wchar_t* endp = nullptr;
                long v = wcstol(hex, &endp, 16);
                if (endp && *endp == 0 && v > 0) { out += (wchar_t)v; i += 4; break; }
            }
            out += L'u';
            break;
        }
        default: out += e; break;
        }
    }
    return out;
}

/* 抓一本书的完整目录（只在 host 是 quanben.io 时调用）。
 * 两步：先 GET list.html 拿 cookie + cb + book_id，再 GET JSONP 拿完整目录。 */
static bool QbFetchToc(const std::wstring& bookUrl, std::vector<RawLink>& out, std::wstring& err)
{
    out.clear();

    /* 1) 归一化成 list.html：用户可能贴的是书籍首页 /n/xxx/ 或章节页 */
    std::wstring origin;
    size_t p = FindCI(bookUrl, L"//", 0);
    if (p != std::wstring::npos) {
        size_t slash = bookUrl.find(L'/', p + 2);
        origin = bookUrl.substr(0, slash == std::wstring::npos ? bookUrl.size() : slash);
    }
    if (origin.empty()) { err = L"网址看不懂，没法抓目录。"; return false; }

    size_t ns = FindCI(bookUrl, L"/n/", 0);
    if (ns == std::wstring::npos) { err = L"这不是全本小说网的书籍页（网址里没有 /n/）。"; return false; }
    size_t e2 = bookUrl.find(L'/', ns + 3);
    std::wstring slug = (e2 == std::wstring::npos) ? bookUrl.substr(ns + 3)
                                                   : bookUrl.substr(ns + 3, e2 - ns - 3);
    if (slug.empty()) { err = L"网址里没有书名标识。"; return false; }
    std::wstring listUrl = origin + L"/n/" + slug + L"/list.html";

    /* cookie 罐：两趟请求共用，少了它 JSONP 只会回"参数错误" */
    wchar_t tmpDir[MAX_PATH] = { 0 };
    GetTempPathW(MAX_PATH, tmpDir);
    std::wstring dir = std::wstring(tmpDir) + L"NovelReaderCurl";
    CreateDirectoryW(dir.c_str(), nullptr);
    wchar_t jar[80];
    swprintf(jar, 80, L"\\qb%08x_%08x.txt", (unsigned)GetTickCount(),
             (unsigned)(GetCurrentThreadId() & 0xFFFF));
    std::wstring jarPath = dir + jar;
    DeleteFileW(jarPath.c_str());

    std::string page;
    if (!QbCurl(listUrl, jarPath, std::wstring(), page, err)) {
        DeleteFileW(jarPath.c_str());
        return false;
    }
    std::wstring html = BytesToText(page);

    /* 2) 从页面里抠 cb 和 book_id */
    std::wstring cb;
    std::vector<std::vector<std::wstring> > ms;
    std::wstring e2s;
    if (RegexFindAll(html, L"callback='([0-9a-fA-F]{4,16})'", ms, e2s, 4) && !ms.empty() && ms[0].size() > 1)
        cb = ms[0][1];
    std::wstring bookId;
    if (RegexFindAll(html, L"load_more\\('([0-9]{1,12})'\\)", ms, e2s, 4) && !ms.empty() && ms[0].size() > 1)
        bookId = ms[0][1];
    if (cb.empty() || bookId.empty()) {
        DeleteFileW(jarPath.c_str());
        err = L"全本小说网的目录页结构变了（找不到展开目录用的令牌），这个源暂时用不了。";
        return false;
    }

    /* 3) 请求 JSONP，拿完整目录 */
    std::wstring jsonp = origin + L"/index.php?c=book&a=list.jsonp&callback=" + cb +
                         L"&book_id=" + bookId + L"&b=" + QbToken(cb);
    std::string raw;
    if (!QbCurl(jsonp, jarPath, listUrl, raw, err)) {
        DeleteFileW(jarPath.c_str());
        return false;
    }
    DeleteFileW(jarPath.c_str());

    std::wstring jtext = BytesToText(raw);
    /* 4) 从 {"content":"…"} 里把那段 HTML 掏出来再解转义 */
    size_t key = jtext.find(L"\"content\":\"");
    if (key == std::wstring::npos) {
        err = L"目录接口返回的内容看不懂（可能被限流了），等一下再试。";
        return false;
    }
    size_t i = key + 11;
    std::wstring esc;
    while (i < jtext.size()) {
        wchar_t c = jtext[i];
        if (c == L'\\' && i + 1 < jtext.size()) { esc += c; esc += jtext[i + 1]; i += 2; continue; }
        if (c == L'"') break;
        esc += c;
        i++;
    }
    std::wstring tocHtml = QbJsonUnescape(esc);
    if (tocHtml.empty()) { err = L"目录是空的，这本书可能还没开始连载。"; return false; }

    /* 5) 章节链接：<a href="/n/xxx/37.html" itemprop="url"><span…>第37章 三不练</span></a> */
    if (!RegexFindAll(tocHtml, L"<a href=\"([^\"]+[.]html)\"[^>]*>([\\s\\S]{1,160}?)</a>", ms, e2s,
                      (size_t)kMaxChapters * 2)) {
        err = e2s;
        return false;
    }
    for (size_t k = 0; k < ms.size(); k++) {
        if (ms[k].size() < 3) continue;
        std::wstring abs = UrlResolve(origin + L"/n/" + slug + L"/", TrimW(ms[k][1]));
        std::wstring t = TrimW(LinkTextToPlain(ms[k][2]));
        if (abs.empty() || t.empty()) continue;
        bool dup = false;
        for (size_t q = 0; q < out.size(); q++) {
            if (out[q].url == abs) { dup = true; break; }
        }
        if (dup) continue;
        RawLink lk;
        lk.url = abs;
        lk.text = t;
        out.push_back(lk);
        if ((int)out.size() >= kMaxChapters) break;
    }
    /* 6) 把 list.html 上的章节也合并进来。
     * 站点的 JSONP 只给"中间那一段"（实测 37..2431），开头 1..24 章与最后 14 章
     * 只出现在页面本身。只信 JSONP 会导致下载出来的书缺开头、缺结尾，
     * 所以两边都收，再按网址里的章节序号排序去重。 */
    {
        std::vector<std::vector<std::wstring> > ms2;
        std::wstring e3;
        const std::wstring prefix = L"/n/" + slug + L"/";
        if (RegexFindAll(html, L"<a href=\"([^\"]+[.]html)\"[^>]*>([\\s\\S]{1,160}?)</a>", ms2, e3,
                         (size_t)kMaxChapters * 2)) {
            for (size_t k = 0; k < ms2.size(); k++) {
                if (ms2[k].size() < 3) continue;
                std::wstring abs = UrlResolve(origin + prefix, TrimW(ms2[k][1]));
                if (abs.empty() || abs.find(prefix) == std::wstring::npos) continue;
                if (QbChapterNo(abs) <= 0) continue;           /* 只要数字章节页 */
                std::wstring t = TrimW(LinkTextToPlain(ms2[k][2]));
                if (t.empty()) continue;
                bool dup = false;
                for (size_t q = 0; q < out.size(); q++) {
                    if (out[q].url == abs) { dup = true; break; }
                }
                if (dup) continue;
                RawLink lk;
                lk.url = abs;
                lk.text = t;
                out.push_back(lk);
            }
        }
        /* 排序：按章节序号升序。stable_sort 保证序号相同（理论上不会有）时保持原顺序 */
        std::stable_sort(out.begin(), out.end(), [](const RawLink& a, const RawLink& b) {
            return QbChapterNo(a.url) < QbChapterNo(b.url);
        });
        if ((int)out.size() > kMaxChapters) out.resize((size_t)kMaxChapters);
    }

    if (out.empty()) {
        err = L"目录接口通了，但里面一条章节链接都没解析出来（规则要按站点改版更新）。";
        return false;
    }
    return true;
}

bool WebSourceFetchBookEx(const BookSource& src, const std::wstring& bookUrl,
                          std::wstring& text, std::wstring& title, std::wstring& err,
                          WebProgressFn progress, void* ctx, const std::wstring& knownTitle)
{
    text.clear();
    title.clear();
    err.clear();

    std::wstring url = TrimW(bookUrl);
    if (!WebIsUrl(url)) { err = L"这不像一个网址（要以 http:// 或 https:// 开头）。"; return false; }

    /* 1) 书籍页：拿章节列表 + 书名 */
    if (progress && !progress(ctx, 0, 0, L"正在打开书籍页…")) { err = L"已取消。"; return false; }
    std::string body;
    std::wstring base = url, e1;
    if (!WebFetchUrl(url, body, base, e1)) { err = std::wstring(L"打不开书籍页：") + e1; return false; }
    std::wstring html = BytesToText(body);
    body.clear();
    body.shrink_to_fit();

    /* 先按"目录容器起点"把页面切小：书籍页往往还有推荐位、评论、新书榜，
     * 里面同样会出现"第几章"字样，不切就会混进目录。 */
    std::wstring seg = html;
    std::wstring start = TrimW(src.tocStart);
    if (!start.empty()) {
        size_t p = FindCI(html, start, 0);
        if (p != std::wstring::npos) {
            size_t e = FindCI(html, L"</ul", p);
            if (e == std::wstring::npos) e = html.size();
            seg = html.substr(p, e - p);
        }
    }

    std::vector<RawLink> chapters;
    /* 全本小说网：目录要过一段带随机令牌的 JSONP，正则表达不了 → 走站点适配 */
    const bool byQuanben = (HostLowerOf(url).find(L"quanben.io") != std::wstring::npos);
    if (byQuanben) {
        if (!QbFetchToc(url, chapters, err)) return false;
    } else if (TrimW(src.tocRe).empty()) {
        /* 没写目录规则：用通用的"目录页识别"（认得第N章、序章、Chapter N…） */
        std::vector<RawLink> all;
        ExtractLinks(seg, base, all);
        FilterChapters(all, base, chapters);
    } else {
        std::vector<std::vector<std::wstring> > ms;
        if (!RegexFindAll(seg, src.tocRe, ms, err, (size_t)kMaxChapters * 2)) return false;

        std::vector<RawLink> all, good;
        for (size_t i = 0; i < ms.size(); i++) {
            if (ms[i].size() < 3) continue;
            std::wstring abs = UrlResolve(base, TrimW(ms[i][1]));
            std::wstring t = TrimW(LinkTextToPlain(ms[i][2]));
            if (abs.empty() || t.empty()) continue;

            bool dup = false;
            for (size_t k = 0; k < all.size(); k++) {
                if (all[k].url == abs) { dup = true; break; }
            }
            if (dup) continue;

            RawLink lk;
            lk.url = abs;
            lk.text = t;
            all.push_back(lk);
            /* 名字像章节的收进 good：站点目录里常混着"展开全部""返回目录"这类链接 */
            if (BookLooksLikeChapterTitle(t)) good.push_back(lk);
            if ((int)all.size() >= kMaxChapters) break;
        }
        /* good 为空说明这个站的章节名不是"第N章"这种写法，那就全收 */
        chapters = good.empty() ? all : good;
    }

    if (chapters.empty()) {
        err = L"这一页里没找到章节列表：可能不是书籍页，或者书源的目录规则要改。"
              L"也可以试试「文件 → 打开网页小说」直接贴目录页网址。";
        return false;
    }

    /* 书名：调用方给的最干净（搜索结果里的书名），其次书籍页 <h1>，最后网页标题 */
    if (!knownTitle.empty()) title = TrimW(knownTitle);
    if (title.empty()) {
        size_t h1 = FindCI(html, L"<h1", 0);
        if (h1 != std::wstring::npos) {
            size_t ge = html.find(L'>', h1);
            if (ge != std::wstring::npos) {
                size_t hc = FindCI(html, L"</h1", ge);
                if (hc != std::wstring::npos)
                    title = TrimW(LinkTextToPlain(html.substr(ge + 1, hc - ge - 1)));
            }
        }
    }
    if (title.empty()) title = ExtractTitle(html);
    if (title.empty()) title = L"网页小说";
    if (title.size() > 60) title.resize(60);
    html.clear();

    /* 2) 逐章抓正文。个别章失败就跳过，连续失败太多才整体放弃。
     *    1.9.0 起改成"一批 6 章并发"（FetchPagesParallel → 一次 curl --parallel）：
     *    以前每章之间还要 Sleep(250) 防限流，一千章光等待就四分多钟；
     *    现在批与批之间只歇 80 ms，把等待重叠掉，现场实测单章约 0.15~0.25 秒。 */
    const int total = (int)chapters.size();
    int done = 0, errInARow = 0;
    const std::wstring contentRe = TrimW(src.contentRe);
    int i = 0;
    int kBatch = BatchSizeNow();          /* 一批抓几章：自适应 4~16，见 BatchFeedback */
    bool stopped = false;
    while (i < total && !stopped) {
        if (text.size() > kMaxTotalChars) break;
        int cnt = total - i;
        if (cnt > kBatch) cnt = kBatch;

        /* 取消检查放在每一批的开头：用户按 ESC 立刻停，不必等这批全抓完 */
        if (progress) {
            wchar_t msg[256];
            swprintf(msg, 256, L"正在抓 %d/%d：%s", i + 1, total, chapters[i].text.c_str());
            if (!progress(ctx, done, total, msg)) { err = L"已取消，已抓到的部分仍然保留。"; break; }
        }

        std::vector<std::wstring> urls;
        urls.reserve((size_t)cnt);
        for (int k = 0; k < cnt; k++) urls.push_back(chapters[i + k].url);

        std::vector<std::string> bodies;
        std::vector<std::wstring> finals;
        std::vector<char> oks;
        FetchPagesParallel(urls, bodies, finals, oks);

        int okCount = 0;
        for (int k = 0; k < cnt; k++) if (oks[k]) okCount++;
        BatchFeedback(okCount, cnt);
        NrTrace(L"BATCH size=%d ok=%d next=%d", cnt, okCount, s_batchWant);
        /* 整批全灭先歇一下：这时候继续冲只会让站点把 IP 记得更牢 */
        if (okCount == 0) Sleep(1500);

        for (int k = 0; k < cnt; k++) {
            if (text.size() > kMaxTotalChars) { stopped = true; break; }
            if (!oks[k]) {
                if (++errInARow >= kMaxErrInARow) {
                    err = std::wstring(L"连续 ") + std::to_wstring(kMaxErrInARow) + L" 章抓取失败，已停止。";
                    stopped = true;
                    break;
                }
                continue;
            }
            errInARow = 0;

            std::wstring chtml = BytesToText(bodies[k]);
            std::wstring ctext;
            if (!contentRe.empty()) ctext = TextFromContentRule(chtml, contentRe);
            if (ctext.empty()) ctext = SourceCleanParagraphs(FormatHtmlToText(chtml));   /* 兜底 */
            chtml.clear();

            /* 章节标题单独一行：BookLoad 靠"第 N 章"这类写法分章，
             * 标题在，目录、上一章/下一章、进度百分比就全都自动正确。 */
            text += chapters[i + k].text;
            text += L"\n";
            text += ctext;
            text += L"\n\n";
            done++;
            if (progress) progress(ctx, done, total, L"");
        }

        i += cnt;
        kBatch = BatchSizeNow();
        /* 批间小歇：既给站点一个喘息，也避开按秒计的限流阈值。
         * 80 ms 是实测的折中：再大会拖慢，再小偶尔会被 429。 */
        if (!stopped && i < total) Sleep(80);
    }

    InetCloseAll();
    if (TrimW(text).empty()) {
        err = L"章节列表找到了，但正文一个字都没抓到（可能需要登录，或者正文由脚本动态加载）。";
        return false;
    }
    return true;
}

/* 下面两个是"用当前书源"的便捷入口：界面和命令行工具都走它们，
 * 书源切换后不用改任何调用点。 */
bool WebSourceSearch(const std::wstring& keyword, std::vector<WebBookHit>& out,
                     std::wstring& err, int timeoutMs)
{
    if (SourceList().empty()) SourceLoad();
    int idx = SourceCurrent();
    return WebSourceSearchEx(SourceList()[(size_t)idx], keyword, out, err, timeoutMs);
}

/* 1.8.0：多书源并发搜索（说明见 web.h）。
 * 实现上刻意用了"每源一条线程、结果写进自己的槽位"的最笨办法：
 *   - 每个线程只碰自己的 vector，不需要在解析阶段加锁（锁只在合并时用一次，
 *     其实连合并都不需要锁 —— 线程 join 之后主线程统一读）；
 *   - 并发数限 6：一次开十几个线程去轰同一个站点/同一台机器没有意义，
 *     反而更容易触发限流和 Cloudflare 人机验证；
 *   - 一个源失败不算整体失败：errs 里记下原因，其他源的结果照常返回。
 * 同名去重做在这里而不是 WebSourceSearchEx 里：单个源内部已经按网址去过重，
 * 跨源时同一本书的网址不一样，只能按书名（去掉书名号、空白）判断。 */
static std::wstring HitTitleKey(const std::wstring& t)
{
    /* 只保留"字"，去掉《》<>【】空白和标点：同一个书名在不同站的写法常差这几个符号 */
    std::wstring k;
    k.reserve(t.size());
    for (size_t i = 0; i < t.size(); i++) {
        wchar_t c = t[i];
        if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == 0x3000) continue;
        if (c == L'《' || c == L'》' || c == L'<' || c == L'>' || c == L'【' || c == L'】' ||
            c == L'（' || c == L'）' || c == L'"' || c == L'\'' || c == L'·' || c == L'-' ||
            c == L'_' || c == L'.' || c == L'。' || c == L'，' || c == L'：' || c == L'!') continue;
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
        k.push_back(c);
    }
    return k;
}

bool WebSourceSearchAll(const std::vector<BookSource>& srcs, const std::wstring& keyword,
                        std::vector<WebBookHit>& out, std::vector<std::wstring>& errs,
                        int timeoutMs)
{
    out.clear();
    errs.assign(srcs.size(), std::wstring());
    if (srcs.empty()) return false;

    const std::wstring kw = TrimW(keyword);
    if (kw.empty()) {
        if (!errs.empty()) errs[0] = L"请先在搜索框里输入书名或作者。";
        return false;
    }

    /* 每个源一个槽位，线程只写自己的槽位（所以不用锁） */
    std::vector<std::vector<WebBookHit> > hits(srcs.size());
    std::vector<std::wstring> localErrs(srcs.size());
    std::vector<char> okFlag(srcs.size(), 0);

    /* 简单的并发闸门：同时最多 6 条线程在跑（总数可能十几条，排队进来） */
    const int kMaxParallel = 6;
    size_t next = 0;

    /* 用一批 std::thread 处理：先把所有源都排进线程池，再 join 全部。
     * 闸门用一个自增下标 + 互斥锁实现（比条件变量简单，且这里临界区极短）。 */
    SRWLOCK idxLock = SRWLOCK_INIT;
    std::vector<std::thread> workers;
    const int workerCount = (int)(srcs.size() < (size_t)kMaxParallel ? srcs.size() : (size_t)kMaxParallel);

    for (int w = 0; w < workerCount; w++) {
        workers.push_back(std::thread([&]() {
            for (;;) {
                size_t idx;
                AcquireSRWLockExclusive(&idxLock);
                idx = next < srcs.size() ? next++ : srcs.size();
                ReleaseSRWLockExclusive(&idxLock);
                if (idx >= srcs.size()) return;

                std::wstring e;
                bool ok = false;
                try {
                    ok = WebSourceSearchEx(srcs[idx], kw, hits[idx], e, timeoutMs);
                } catch (const std::exception&) {
                    /* 正则库在畸形规则下会抛异常（std::regex_error 继承自 std::exception）：
                     * 必须挡住，否则一个坏规则会带走整个搜索 */
                    hits[idx].clear();
                    e = L"这个书源的规则写错了（正则表达式无效），在「书源管理」里检查一下。";
                    ok = false;
                } catch (...) {
                    hits[idx].clear();
                    e = L"这个书源搜索时出了未知错误。";
                    ok = false;
                }
                localErrs[idx] = e;
                okFlag[idx] = ok ? 1 : 0;
            }
        }));
    }
    for (size_t i = 0; i < workers.size(); i++) {
        if (workers[i].joinable()) workers[i].join();
    }

    /* 合并：按书源顺序，同名只留第一条（结果里带着 srcIdx，下载时用对应的规则） */
    std::vector<std::wstring> seen;
    size_t okCount = 0;
    for (size_t i = 0; i < srcs.size(); i++) {
        errs[i] = localErrs[i];
        if (!okFlag[i]) continue;
        okCount++;
        for (size_t k = 0; k < hits[i].size(); k++) {
            WebBookHit h = hits[i][k];
            std::wstring key = HitTitleKey(h.title);
            if (key.empty()) continue;
            bool dup = false;
            for (size_t s = 0; s < seen.size(); s++) {
                if (seen[s] == key) { dup = true; break; }
            }
            if (dup) continue;
            seen.push_back(key);
            h.srcIdx = (int)i;
            out.push_back(h);
            if (out.size() >= 200) break;       /* 合并结果也设个上限，列表再长也没人翻 */
        }
    }

    if (okCount == 0) {
        /* 全军覆没：把第一个非空错误抬到 errs[0]，调用方好显示 */
        for (size_t i = 0; i < errs.size(); i++) {
            if (!errs[i].empty()) {
                if (errs[0].empty()) errs[0] = errs[i];
                break;
            }
        }
    }
    return !out.empty();
}

bool WebSourceFetchBook(const std::wstring& bookUrl, std::wstring& text, std::wstring& title,
                        std::wstring& err, WebProgressFn progress, void* ctx,
                        const std::wstring& knownTitle)
{
    if (SourceList().empty()) SourceLoad();
    int idx = SourceCurrent();
    return WebSourceFetchBookEx(SourceList()[(size_t)idx], bookUrl, text, title, err,
                                progress, ctx, knownTitle);
}
