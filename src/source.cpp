/* source.cpp - 书源的存取与内置示例源
 * ============================================================================
 * 这里只负责"书源怎么存、怎么读、怎么增删"，真正拿规则去抓网页的代码在
 * web.cpp（WebSourceSearchEx / WebSourceFetchBookEx）。分开的原因是：
 *   - 本文件几乎不碰网络，改坏了最多是列表读不出来，不会影响抓书；
 *   - 书源是用户数据，必须能单独备份（就是 NovelReader.ini 的 [sources] 段）。
 *
 * 存储格式（写在 NovelReader.ini 里，纯文本，用户可以直接手改）：
 *   [sources]
 *   n=2
 *   cur=0
 *   s0_name=内置示例源
 *   s0_search=https://…?q={kw}
 *   s0_list=<a href="([^"]+)"…>…
 *   s0_tocstart=category-toc-list
 *   s0_toc=<a href="([^"]+)[.]html"…>([^<]+)</a>
 *   s0_content=<div[^>]*id="neirong"[^>]*>([\s\S]*?)</div>
 *   s1_name=…
 *
 * 0 号永远是内置源：SourceEnsureBuiltin 会强制把 0 号设成内置源，
 * 这样即使用户把 [sources] 整段删掉、或者手改坏了，程序启动后仍然有一个能用的源。
 * ============================================================================ */
#include "common.h"
#include "source.h"

#include <string>
#include <vector>

/* 书源个数上限。ini 里每个源要占 6 个键，16 个已经足够，
 * 再多界面上的下拉框就长得没法用了。 */
static const int kMaxSources = 16;

/* 全部书源。0 号恒为内置源（SourceEnsureBuiltin 保证）。 */
static std::vector<BookSource> s_sources;

/* 当前选中的书源下标。真实值从 ini 的 cur 读，越界时由 SourceCurrent 夹回 0。 */
static int s_current = 0;

/* 内置示例源：一个结构典型的小说站（搜索页 → 书籍页目录 → 章节页正文）。
 * 用户可以在「书源管理」里照着它改，或者直接改成自己想看的站。
 *
 * 规则里故意只用最朴素的写法，方便用户对照理解：
 *   - 用 [^"] 而不是 .*? 来取属性，避免贪婪匹配跑过头；
 *   - 用 [.] 而不是 \. ，因为在 ini 里反斜杠要写两遍，容易互相踩；
 *   - 正文用 [\s\S]*? 惰性匹配到第一个 </div>，正好是正文容器的结尾。 */
const BookSource& SourceBuiltin()
{
    static BookSource s_builtin;
    static bool s_init = false;
    if (!s_init) {
        s_builtin.name = L"无忧书城（内置）";
        s_builtin.search = L"https://www.51shucheng.net/search?q={kw}";
        /* 结果页：<h3><a href="书籍页">书名</a></h3><p class="search-book-author">…
         * 2025 年这个站把书名从 <a><h3>…</h3></a> 改成了 <h3><a>…</a></h3>，
         * 旧规则就一条都匹配不到（表现为"这个书源没搜到结果"）。
         * 简介那两段整体可选：没有简介也不能让整条匹配失败。 */
        s_builtin.listRe = L"<h3><a href=\"([^\"]+)\"[^>]*>([^<]+)</a></h3>"
                           L"(?:<p class=\"search-book-author\">[^<]*<a[^>]*>[^<]*</a></p>"
                           L"<p class=\"search-book-intro\">([^<]*))?";
        /* 目录容器起点：先切到这一段再跑目录正则，
         * 免得把"推荐阅读""新书榜"里同样叫"第几章"的链接混进来。 */
        s_builtin.tocStart = L"category-toc-list";
        /* 目录：<li><a href="…/23716.html" title="书名 第一章 xxx">第一章 xxx</a></li> */
        s_builtin.tocRe = L"<a href=\"([^\"]+[.]html)\"[^>]*>([^<]{1,60})</a>";
        /* 正文：<div class="neirong" id="neirong"><p>…</p>…</div> */
        s_builtin.contentRe = L"<div[^>]*id=\"neirong\"[^>]*>([\\s\\S]*?)</div>";
        s_builtin.builtin = true;
        s_init = true;
    }
    return s_builtin;
}

std::vector<BookSource>& SourceList()
{
    return s_sources;
}

/* 出厂自带的第二个书源：52书库（52shuku.net）。
 *
 * 这个站和内置源的结构完全不同，是"整本分页"型的：
 *   - 搜索页 https://www.52shuku.net/so/search.php?q={kw}
 *     结果条目：<article class="excerpt"> … <a href="书页"><h4>1. <em>书名</em></h4></a>
 *   - 书籍页没有章节列表，只有整本分页：第 1 页、第 2 页 … 第 126 页
 *     （<ul class="list clearfix"><li class="mulu"><a href="xxx_2.html">第1页</a>）
 *   - 每"页"的正文在 <article class="article-content"> 里，真正的"第X章"标题
 *     是正文里的 <p>　　第一章 药族</p>。
 *
 * 所以这里的规则是"每一页当一章下载"，下完再由程序自己的分章逻辑
 * （book.cpp 的 IsChapterLine）从正文里认出真正的第X章 —— 阅读体验和普通书一样，
 * 只是目录页会先看到一串"第N页"。这是在没有"目录页"可爬的站上唯一能work的办法。
 *
 * 之所以做成 preset 而不是让用户自己抄：这套规则里的 126 页要一页不落地拼起来，
 * 少一页就中间断章，用户很难自己调对。 */
const BookSource& SourcePreset52shuku()
{
    static BookSource s_src;
    static bool s_init = false;
    if (!s_init) {
        s_src.name = L"52书库（整本分页）";
        s_src.search = L"https://www.52shuku.net/so/search.php?q={kw}";
        /* 第 1 组=书籍页，第 2 组=书名（里面混着 <em> 高亮，由 CleanBookTitle 洗掉） */
        s_src.listRe = L"<article class=\"excerpt\">[\\s\\S]{0,400}?<a href=\"([^\"]+)\"><h4>([\\s\\S]*?)</h4>";
        /* 目录容器起点：整本分页的那个 ul */
        s_src.tocStart = L"<ul class=\"list clearfix\">";
        /* 目录：<li class="mulu"><a href=".../hu2E_2.html">第1页</a></li>
         * 只认"第N页"这种文字的链接 —— 书籍页整个 <ul> 后面还跟着推荐位、
         * 上一本/下一本的链接，放宽了会把推荐书当章节，弄出几千条假目录。 */
        s_src.tocRe = L"<a href=\"([^\"]+?)\">(第[0-9]+页)</a>";
        /* 正文：<article class="article-content"> … </article> */
        s_src.contentRe = L"<article class=\"article-content\"[^>]*>([\\s\\S]*?)</article>";
        s_src.builtin = false;
        s_init = true;
    }
    return s_src;
}

/* 出厂预设源之三：全本小说网（quanben.io）。
 *
 * 结构：搜索页 /index.php?c=book&a=search&keywords={kw}
 *       结果 <div class="list2">…<h3><a href="/n/<slug>/"><span itemprop="name">书名</span></a></h3>
 *       章节页 /n/<slug>/<N>.html，正文 <div id="content">…</div>
 *
 * 注意：这个站的"目录"不靠这里的三条目录规则，而是由 web.cpp 里的
 * QbFetchToc() 站点适配去抠（目录藏在带随机令牌的 JSONP 里）。
 * 这里留的 tocStart/tocRe 只是兜底：万一段适配失效，还能按页面上的
 * "前 24 章 + 最后 14 章"抓个残缺目录，而不是一条都抓不到。 */
const BookSource& SourcePresetQuanben()
{
    static BookSource s_src;
    static bool s_init = false;
    if (!s_init) {
        s_src.name = L"全本小说网";
        s_src.search = L"https://www.quanben.io/index.php?c=book&a=search&keywords={kw}";
        s_src.listRe = L"<a href=\"(/n/[^\"]+/)\"[^>]*><span[^>]*>([^<]{1,80})</span>";
        s_src.tocStart = L"id=\"detail\"";
        s_src.tocRe = L"<a href=\"([^\"]+[.]html)\"[^>]*>([\\s\\S]{1,120}?)</a>";
        s_src.contentRe = L"<div id=\"content\"[^>]*>([\\s\\S]*?)</div>";
        s_src.builtin = false;
        s_init = true;
    }
    return s_src;
}

/* 把出厂预设源补齐（按名字判断是否已有）。返回 true 表示这次真的加了东西。
 *
 * 为什么要"按名字补齐"而不是"每次强制覆盖"：
 *   - 老用户 ini 里已经有自己的源，不能被冲掉；
 *   - 但用户又希望升级后自动多出新增的预置源，不用手抄规则。
 * 所以只补"缺的"，已有的同名源尊重用户的修改。 */
bool SourceEnsurePresets()
{
    const BookSource* presets[] = { &SourcePreset52shuku(), &SourcePresetQuanben() };
    bool added = false;
    for (int pi = 0; pi < 2; pi++) {
        const BookSource& p = *presets[pi];
        bool has = false;
        for (size_t i = 0; i < s_sources.size(); i++) {
            if (lstrcmpiW(s_sources[i].name.c_str(), p.name.c_str()) == 0) { has = true; break; }
        }
        if (!has && (int)s_sources.size() < kMaxSources) {
            s_sources.push_back(p);
            added = true;
        }
    }
    return added;
}

/* 保证 0 号是内置源。返回值表示"这次有没有真的动过列表"。 */
void SourceEnsureBuiltin()
{
    if (s_sources.empty()) {
        s_sources.push_back(SourceBuiltin());
        return;
    }
    /* 0 号存在但不是内置源（老版本 ini 里 0 号是别的源，或者被手改坏了）：
     * 直接把内置源塞回 0 号，用户自己加的那些源仍然留在后面。 */
    if (!s_sources[0].builtin || s_sources[0].name != SourceBuiltin().name) {
        BookSource keep = s_sources[0];
        (void)keep;
        s_sources[0] = SourceBuiltin();
    }
}

/* 把 [sources] 段里第 i 个源的所有键读出来。空名字视为"没有这个源"。 */
static bool SourceReadKey(int i, BookSource& out)
{
    wchar_t sec[] = L"sources";
    std::wstring prefix = L"s" + std::to_wstring(i) + L"_";

    std::wstring name = IniGetStr(sec, (prefix + L"name").c_str(), L"");
    if (name.empty()) return false;

    out.name = name;
    out.search = IniGetStr(sec, (prefix + L"search").c_str(), L"");
    out.listRe = IniGetStr(sec, (prefix + L"list").c_str(), L"");
    out.tocStart = IniGetStr(sec, (prefix + L"tocstart").c_str(), L"");
    out.tocRe = IniGetStr(sec, (prefix + L"toc").c_str(), L"");
    out.contentRe = IniGetStr(sec, (prefix + L"content").c_str(), L"");
    out.builtin = (i == 0);
    return true;
}

void SourceLoad()
{
    s_sources.clear();

    int n = IniGetInt(L"sources", L"n", 0);
    if (n > kMaxSources) n = kMaxSources;
    for (int i = 0; i < n; i++) {
        BookSource src;
        if (!SourceReadKey(i, src)) continue;
        s_sources.push_back(src);
    }

    const bool hadBuiltin = !s_sources.empty() && s_sources[0].builtin;
    SourceEnsureBuiltin();

    /* 出厂预设源按名字补齐：老用户升级后自动多出新增的预置源，
     * 同名的源不动（用户可能已经按自己的站点改过规则）。 */
    const bool addedPreset = SourceEnsurePresets();

    s_current = IniGetInt(L"sources", L"cur", 0);
    if (s_current < 0 || s_current >= (int)s_sources.size()) s_current = 0;

    /* 第一次运行（ini 里还没有 [sources] 段）就把内置源写下去：
     * 用户打开 ini 就能看到一个现成的例子，照着改最快。
     * 新补上预置源时也顺手落盘一次，这样下次启动不会再走"补齐"分支。 */
    if (!hadBuiltin || addedPreset) SourceSave();
}

void SourceSave()
{
    SourceEnsureBuiltin();

    wchar_t sec[] = L"sources";
    /* 先读上一次的个数，再写新的 n：顺序反了 oldN 恒等于新值，
     * 下面"清理幽灵书源"的循环就永远不执行（删掉的书源键会一直留在 ini 里）。 */
    int oldN = IniGetInt(sec, L"n", 0);
    IniSetInt(sec, L"n", (int)s_sources.size());
    IniSetInt(sec, L"cur", s_current);

    for (size_t i = 0; i < s_sources.size(); i++) {
        std::wstring prefix = L"s" + std::to_wstring(i) + L"_";
        const BookSource& src = s_sources[i];
        IniSetStr(sec, (prefix + L"name").c_str(), src.name.c_str());
        IniSetStr(sec, (prefix + L"search").c_str(), src.search.c_str());
        IniSetStr(sec, (prefix + L"list").c_str(), src.listRe.c_str());
        IniSetStr(sec, (prefix + L"tocstart").c_str(), src.tocStart.c_str());
        IniSetStr(sec, (prefix + L"toc").c_str(), src.tocRe.c_str());
        IniSetStr(sec, (prefix + L"content").c_str(), src.contentRe.c_str());
    }

    /* 删掉的源要把旧键清空，否则下次 n 变小后那些键还躺在 ini 里，
     * 用户手改 ini 时会看到一堆"幽灵书源"。
     * 只清到"上一次写进 ini 的个数"为止 —— 全清到 kMaxSources 会让新装的
     * ini 里多出 90 行空键，反而更难手改。 */
    if (oldN > kMaxSources) oldN = kMaxSources;
    for (size_t i = s_sources.size(); i < (size_t)oldN; i++) {
        std::wstring prefix = L"s" + std::to_wstring(i) + L"_";
        IniSetStr(sec, (prefix + L"name").c_str(), L"");
        IniSetStr(sec, (prefix + L"search").c_str(), L"");
        IniSetStr(sec, (prefix + L"list").c_str(), L"");
        IniSetStr(sec, (prefix + L"tocstart").c_str(), L"");
        IniSetStr(sec, (prefix + L"toc").c_str(), L"");
        IniSetStr(sec, (prefix + L"content").c_str(), L"");
    }
}

int SourceCurrent()
{
    if (s_sources.empty()) return 0;
    if (s_current < 0 || s_current >= (int)s_sources.size()) s_current = 0;
    return s_current;
}

void SourceSetCurrent(int idx)
{
    if (idx < 0 || idx >= (int)s_sources.size()) return;
    s_current = idx;
    IniSetInt(L"sources", L"cur", s_current);
}

int SourceAdd()
{
    if ((int)s_sources.size() >= kMaxSources) return -1;
    BookSource src;
    src.name = L"新书源";
    src.builtin = false;
    s_sources.push_back(src);
    SourceSave();
    return (int)s_sources.size() - 1;
}

bool SourceDelete(int idx)
{
    if (idx <= 0 || idx >= (int)s_sources.size()) return false;
    if (s_sources[idx].builtin) return false;    /* 内置源只能改不能删 */
    s_sources.erase(s_sources.begin() + idx);
    if (s_current >= (int)s_sources.size()) s_current = 0;
    SourceSave();
    return true;
}
