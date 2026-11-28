/* srccur.cpp - 开发自检：列出 ini 里的书源、或切换当前书源。
 * 用法：
 *   srccur.exe                 列出所有书源（下标 + 名字 + 搜索模板）
 *   srccur.exe <下标>          把第 N 个书源设为当前
 * 只在开发时用，不参与正式构建。 */
#include "../src/common.h"
#include "../src/source.h"

#include <cstdio>

static void Say(const std::wstring& s)
{
    std::string u;
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    if (n > 0) {
        u.resize((size_t)n);
        WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &u[0], n, nullptr, nullptr);
    }
    u += "\n";
    DWORD w = 0;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), u.data(), (DWORD)u.size(), &w, nullptr);
}

int wmain(int argc, wchar_t** argv)
{
    IniInit();
    SourceLoad();
    if (argc >= 2) {
        int idx = _wtoi(argv[1]);
        if (idx < 0 || idx >= (int)SourceList().size()) { Say(L"下标越界"); return 1; }
        SourceSetCurrent(idx);
        wchar_t b[256];
        swprintf(b, 256, L"当前书源 = %d  %s", idx, SourceList()[(size_t)idx].name.c_str());
        Say(b);
        return 0;
    }
    wchar_t b[256];
    swprintf(b, 256, L"共 %d 个书源，当前 = %d", (int)SourceList().size(), SourceCurrent());
    Say(b);
    for (size_t i = 0; i < SourceList().size(); i++) {
        swprintf(b, 256, L"  [%d] %s", (int)i, SourceList()[i].name.c_str());
        Say(b);
        Say(L"      search: " + SourceList()[i].search);
    }
    return 0;
}
