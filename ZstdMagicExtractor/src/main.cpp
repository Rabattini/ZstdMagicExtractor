#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <memory>
#include <functional>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <zstd.h>

#pragma comment(lib, "Comctl32.lib")
#pragma comment(lib, "Shell32.lib")
#pragma comment(lib, "Ole32.lib")
#pragma comment(lib, "Shlwapi.lib")
#pragma comment(lib, "Uuid.lib")

namespace fs = std::filesystem;

static constexpr UINT WM_APP_LOG = WM_APP + 1;
static constexpr UINT WM_APP_PROG = WM_APP + 2;
static constexpr uint32_t ZSTD_MAGIC = 0xFD2FB528u;
static constexpr uint32_t ZSTD_SKIPPABLE = 0x184D2A50u;
static constexpr uint32_t ZSTD_SKIPPABLE_MASK = 0xFFFFFFF0u;
static constexpr size_t CHUNK = 1u << 20;

static std::wstring latin1_to_wide(const char* s) {
    std::wstring w;
    if (!s) return w;
    while (*s) {
        unsigned char c = (unsigned char)*s++;
        w.push_back((wchar_t)c);
    }
    return w;
}

#define L1(x) latin1_to_wide(x)

static fs::path uniquePath(const fs::path& p) {
    if (!fs::exists(p)) return p;
    fs::path parent = p.parent_path();
    std::wstring stem = p.stem().wstring();
    std::wstring ext = p.has_extension() ? p.extension().wstring() : L"";
    int i = 1;
    while (true) {
        fs::path c = parent / fs::path(stem + L" (" + std::to_wstring(i) + L")" + ext);
        if (!fs::exists(c)) return c;
        ++i;
    }
}

class Reader {
public:
    virtual ~Reader() = default;
    virtual size_t read(uint8_t* d, size_t c) = 0;
    virtual bool skip(uint64_t n) {
        std::vector<uint8_t> t(64 * 1024);
        while (n) {
            size_t k = (size_t)std::min<uint64_t>(t.size(), n);
            size_t r = read(t.data(), k);
            if (r == 0) return false;
            if (r > n) r = (size_t)n;
            n -= r;
        }
        return true;
    }
};

class FileReader : public Reader {
    std::ifstream f;
public:
    explicit FileReader(const fs::path& p) {
        f.open(p, std::ios::binary);
    }
    bool good() const { return f.good(); }
    size_t read(uint8_t* d, size_t c) override {
        if (!f.good()) return 0;
        f.read((char*)d, (std::streamsize)c);
        return (size_t)f.gcount();
    }
};

static inline uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

struct TaskConfig {
    fs::path inPath;
    fs::path outDir;
    fs::path dictPath;
    bool joinFrames = true;
    bool modeCompress = false;
    int zstdLevel = 9;
};

class Extractor {
public:
    using LogCB = std::function<void(const std::wstring&)>;
    using ProgCB = std::function<void(double, const std::wstring&)>;

    Extractor(LogCB l, ProgCB p, std::atomic_bool& c) : log_(l), prog_(p), cancel_(c) {}

    bool run(const TaskConfig& cfg) {
        try {
            fs::create_directories(cfg.outDir);
        }
        catch (...) {}

        std::vector<uint8_t> dict;
        if (!cfg.dictPath.empty() && fs::exists(cfg.dictPath)) {
            std::ifstream df(cfg.dictPath, std::ios::binary);
            dict.assign(std::istreambuf_iterator<char>(df), {});
        }

        FileReader fr(cfg.inPath);
        if (!fr.good()) {
            log_(L1("[ERRO] Nao foi possivel abrir o arquivo de entrada."));
            return false;
        }

        int frames = extractFramesFromStream(cfg.inPath.filename().string(), fr, cfg.outDir, dict, cfg.joinFrames);
        if (frames == 0) {
            log_(L1("Nenhum frame Zstd encontrado."));
            return false;
        }

        log_(L1("Concluido."));
        wchar_t b[96];
        swprintf(b, 96, L"OK: extraidos %d frame(s).", frames);
        log_(b);
        return true;
    }

private:
    LogCB log_;
    ProgCB prog_;
    std::atomic_bool& cancel_;

    int extractFramesFromStream(const std::string& baseName, Reader& reader, const fs::path& outDir, const std::vector<uint8_t>& dict, bool join) {
        int frames = 0;
        std::vector<uint8_t> scan;
        scan.reserve(CHUNK * 2);
        std::vector<uint8_t> inBuf(CHUNK);
        std::unique_ptr<std::ofstream> joinFile;

        if (join) {
            fs::path dst = uniquePath(outDir / fs::path(fs::path(baseName).stem().string() + ".joined"));
            joinFile.reset(new std::ofstream(dst, std::ios::binary));
        }

        auto openOut = [&](int idx) {
            char s[32];
            snprintf(s, sizeof(s), "%04d", idx);
            fs::path out = outDir / fs::path(fs::path(baseName).stem().string() + "_frame_" + s);
            if (fs::exists(out)) out = uniquePath(out);
            return std::make_pair(std::make_unique<std::ofstream>(out, std::ios::binary), out);
            };

        auto fill = [&](size_t need) -> bool {
            while (scan.size() < need) {
                size_t r = reader.read(inBuf.data(), inBuf.size());
                if (r == 0) return false;
                scan.insert(scan.end(), inBuf.begin(), inBuf.begin() + r);
            }
            return true;
            };

        size_t i = 0;
        while (!cancel_) {
            if (!fill(4) && scan.size() < 4) break;
            if (i + 4 > scan.size()) {
                size_t r = reader.read(inBuf.data(), inBuf.size());
                if (r == 0) break;
                scan.insert(scan.end(), inBuf.begin(), inBuf.begin() + r);
                continue;
            }

            uint32_t tag = le32(&scan[i]);
            if ((tag & ZSTD_SKIPPABLE_MASK) == ZSTD_SKIPPABLE && tag != ZSTD_MAGIC) {
                if (!fill(i + 8)) break;
                uint32_t skipLen = le32(&scan[i + 4]);
                if (i + 8 <= scan.size()) scan.erase(scan.begin(), scan.begin() + (long)(i + 8));
                else scan.clear();

                size_t fromBuf = std::min<size_t>(skipLen, scan.size());
                if (fromBuf) scan.erase(scan.begin(), scan.begin() + (long)fromBuf);

                if (skipLen > fromBuf) {
                    if (!reader.skip(skipLen - fromBuf)) break;
                }
                i = 0;
                continue;
            }

            if (tag == ZSTD_MAGIC) {
                auto pr = openOut(++frames);
                auto& of = *pr.first;
                const fs::path& outPath = pr.second;
                std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> dctx(ZSTD_createDCtx(), &ZSTD_freeDCtx);
                std::unique_ptr<ZSTD_DDict, decltype(&ZSTD_freeDDict)> ddict(nullptr, &ZSTD_freeDDict);

                if (!dctx) {
                    --frames;
                    return frames;
                }
                if (!dict.empty()) {
                    ddict.reset(ZSTD_createDDict(dict.data(), dict.size()));
                    if (ddict) ZSTD_DCtx_refDDict(dctx.get(), ddict.get());
                }

                size_t off = i;
                std::vector<uint8_t> outB(CHUNK);
                bool finished = false;
                bool bad = false;

                while (!finished && !cancel_) {
                    if (off >= scan.size()) {
                        size_t r = reader.read(inBuf.data(), inBuf.size());
                        if (r == 0) break;
                        scan.insert(scan.end(), inBuf.begin(), inBuf.begin() + r);
                    }
                    ZSTD_inBuffer ib{ scan.data() + off, scan.size() - off, 0 };
                    while (ib.pos < ib.size) {
                        ZSTD_outBuffer ob{ outB.data(), outB.size(), 0 };
                        size_t ret = ZSTD_decompressStream(dctx.get(), &ob, &ib);
                        if (ZSTD_isError(ret)) {
                            bad = true;
                            break;
                        }
                        if (ob.pos) {
                            of.write((const char*)outB.data(), (std::streamsize)ob.pos);
                            if (joinFile && joinFile->good()) joinFile->write((const char*)outB.data(), (std::streamsize)ob.pos);
                        }
                        if (ret == 0) {
                            finished = true;
                            break;
                        }
                    }
                    off += ib.pos;
                    if (bad) break;
                }

                if (bad || !finished) {
                    if (scan.size() > i + 1) scan.erase(scan.begin(), scan.begin() + (long)(i + 1));
                    else scan.clear();
                    i = 0;
                    of.close();
                    std::error_code ec;
                    fs::remove(outPath, ec);
                    --frames;
                    continue;
                }

                if (off > 0 && off <= scan.size()) scan.erase(scan.begin(), scan.begin() + (long)off);
                else scan.clear();
                i = 0;
                continue;
            }

            ++i;
            if (i > 4096) {
                scan.erase(scan.begin(), scan.begin() + 2048);
                i -= 2048;
            }
        }
        if (joinFile) joinFile->close();
        return frames;
    }
};

class Compressor {
public:
    using LogCB = std::function<void(const std::wstring&)>;
    using ProgCB = std::function<void(double, const std::wstring&)>;

    Compressor(LogCB l, ProgCB p, std::atomic_bool& c) : log_(l), prog_(p), cancel_(c) {}

    bool run(const TaskConfig& cfg) {
        if (!fs::is_directory(cfg.inPath)) {
            log_(L1("[ERRO] Selecione uma pasta de entrada."));
            return false;
        }
        try {
            fs::create_directories(cfg.outDir);
        }
        catch (...) {}

        std::vector<uint8_t> dict;
        if (!cfg.dictPath.empty() && fs::exists(cfg.dictPath)) {
            std::ifstream df(cfg.dictPath, std::ios::binary);
            dict.assign(std::istreambuf_iterator<char>(df), {});
        }

        std::vector<fs::path> files;
        for (auto& e : fs::directory_iterator(cfg.inPath)) {
            if (e.is_regular_file()) files.push_back(e.path());
        }
        std::sort(files.begin(), files.end());

        size_t total = files.size(), idx = 0;
        std::unique_ptr<std::ofstream> joined;
        if (cfg.joinFrames) {
            fs::path jp = uniquePath(cfg.outDir / (cfg.inPath.filename().wstring() + L".joined.zst"));
            joined.reset(new std::ofstream(jp, std::ios::binary));
        }

        std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> cctx(ZSTD_createCCtx(), &ZSTD_freeCCtx);
        if (!cctx) {
            log_(L1("[ERRO] Nao foi possivel criar CCtx."));
            return false;
        }
        std::unique_ptr<ZSTD_CDict, decltype(&ZSTD_freeCDict)> cdict(nullptr, &ZSTD_freeCDict);
        if (!dict.empty()) cdict.reset(ZSTD_createCDict(dict.data(), dict.size(), cfg.zstdLevel));

        for (auto& f : files) {
            if (cancel_) {
                log_(L1("Cancelado pelo usuario."));
                return false;
            }
            ++idx;
            fs::path outOne = uniquePath(cfg.outDir / (f.filename().wstring() + L".zst"));
            std::ofstream out(outOne, std::ios::binary);
            if (!out) {
                log_(L1("[ERRO] Falha criando arquivo de saida."));
                return false;
            }
            std::ifstream in(f, std::ios::binary);
            if (!in) {
                log_(L1("[ERRO] Falha abrindo arquivo de entrada."));
                return false;
            }

            ZSTD_CCtx_setParameter(cctx.get(), ZSTD_c_compressionLevel, cfg.zstdLevel);
            if (cdict) ZSTD_CCtx_refCDict(cctx.get(), cdict.get());

            std::vector<uint8_t> ib(CHUNK), ob(CHUNK);
            ZSTD_inBuffer inb{ nullptr, 0, 0 };
            ZSTD_outBuffer outb{ ob.data(), ob.size(), 0 };
            size_t ret = 0;

            while (true) {
                in.read((char*)ib.data(), (std::streamsize)ib.size());
                inb.src = ib.data();
                inb.size = (size_t)in.gcount();
                inb.pos = 0;
                int last = in.eof() ? 1 : 0;
                do {
                    outb.pos = 0;
                    ret = ZSTD_compressStream2(cctx.get(), &outb, &inb, last ? ZSTD_e_end : ZSTD_e_continue);
                    if (ZSTD_isError(ret)) {
                        log_(L1("[ERRO] Compressao: erro no zstd."));
                        return false;
                    }
                    if (outb.pos) {
                        out.write((const char*)ob.data(), (std::streamsize)outb.pos);
                        if (joined && joined->good()) joined->write((const char*)ob.data(), (std::streamsize)outb.pos);
                    }
                } while (ret != 0);
                if (last) break;
            }
            double frac = total ? (double)idx / (double)total : 1.0;
            prog_(frac, L1("Comprimido: ") + f.filename().wstring());
        }

        if (joined) {
            joined->close();
            log_(L1("Arquivo .joined.zst criado."));
        }
        log_(L1("Concluido."));
        return true;
    }

private:
    LogCB log_;
    ProgCB prog_;
    std::atomic_bool& cancel_;
};

#define IDC_IN_EDIT 1001
#define IDC_IN_BROWSE 1002
#define IDC_OUT_EDIT 1003
#define IDC_OUT_BROWSE 1004
#define IDC_DICT_EDIT 1005
#define IDC_DICT_BROWSE 1006
#define IDC_JOIN 1008
#define IDC_START 1009
#define IDC_CANCEL 1010
#define IDC_LOG 1011
#define IDC_PROGRESS 1012
#define IDC_COMPRESS 1013
#define IDC_LEVEL_EDIT 1014

struct UI {
    HWND hWnd{}, inEdit{}, inBrowse{}, outEdit{}, outBrowse{}, dictEdit{}, dictBrowse{}, join{}, start{}, cancel{}, log{}, prog{}, compress{}, levelEdit{};
    HANDLE hThread{};
    std::atomic_bool cancelFlag{ false };
};

static UI g_ui;

static void AppendLog(const std::wstring& t) {
    int len = GetWindowTextLengthW(g_ui.log);
    SendMessageW(g_ui.log, EM_SETSEL, len, len);
    std::wstring m = t + L"\r\n";
    SendMessageW(g_ui.log, EM_REPLACESEL, FALSE, (LPARAM)m.c_str());
}

static void SetProgress(int v) {
    SendMessageW(g_ui.prog, PBM_SETPOS, (WPARAM)v, 0);
}

static std::wstring OpenFileDialog(HWND owner) {
    wchar_t buf[MAX_PATH] = L"";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"Todos arquivos\0*.*\0\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) return buf;
    return L"";
}

static std::wstring OpenFolderDialog(HWND owner) {
    BROWSEINFOW bi{};
    bi.hwndOwner = owner;
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
    if (pidl) {
        wchar_t path[MAX_PATH];
        if (SHGetPathFromIDListW(pidl, path)) {
            CoTaskMemFree(pidl);
            return path;
        }
        CoTaskMemFree(pidl);
    }
    return L"";
}

struct WorkerArgs {
    TaskConfig cfg;
};

static DWORD WINAPI WorkerProc(LPVOID param) {
    std::unique_ptr<WorkerArgs> args((WorkerArgs*)param);

    auto logCB = [](const std::wstring& s) {
        auto p = new std::wstring(s);
        PostMessageW(g_ui.hWnd, WM_APP_LOG, 0, (LPARAM)p);
        };

    auto progCB = [](double f, const std::wstring& s) {
        auto p = new std::wstring(s);
        int v = (int)std::max(0.0, std::min(100.0, f * 100.0));
        PostMessageW(g_ui.hWnd, WM_APP_PROG, (WPARAM)v, (LPARAM)p);
        };

    bool ok = false;
    if (args->cfg.modeCompress) {
        Compressor c(logCB, progCB, g_ui.cancelFlag);
        ok = c.run(args->cfg);
    }
    else {
        Extractor e(logCB, progCB, g_ui.cancelFlag);
        ok = e.run(args->cfg);
    }

    auto endMsg = new std::wstring(ok ? L1("Concluido com sucesso.") : L1("Concluido com erros."));
    PostMessageW(g_ui.hWnd, WM_APP_LOG, 0, (LPARAM)endMsg);
    PostMessageW(g_ui.hWnd, WM_APP_PROG, (WPARAM)100, (LPARAM)new std::wstring(L""));
    return 0;
}

static void StartWork() {
    wchar_t inBuf[MAX_PATH], outBuf[MAX_PATH], dictBuf[MAX_PATH], levelBuf[16];
    GetWindowTextW(g_ui.inEdit, inBuf, MAX_PATH);
    GetWindowTextW(g_ui.outEdit, outBuf, MAX_PATH);
    GetWindowTextW(g_ui.dictEdit, dictBuf, MAX_PATH);
    GetWindowTextW(g_ui.levelEdit, levelBuf, 16);

    bool doCompress = (SendMessageW(g_ui.compress, BM_GETCHECK, 0, 0) == BST_CHECKED);

    if (doCompress) {
        if (!PathFileExistsW(inBuf) || !PathIsDirectoryW(inBuf)) {
            AppendLog(L1("[ERRO] Selecione uma PASTA para comprimir."));
            return;
        }
    }
    else {
        if (!PathFileExistsW(inBuf)) {
            AppendLog(L1("[ERRO] Arquivo de entrada nao encontrado."));
            return;
        }
    }

    fs::path in = inBuf;
    fs::path out = *outBuf ? fs::path(outBuf) : (in.parent_path() / (in.stem().wstring() + (doCompress ? L"_compressed" : L"_extracted")));

    try {
        fs::create_directories(out);
    }
    catch (...) {}

    fs::path dict = *dictBuf ? fs::path(dictBuf) : fs::path();
    bool join = (SendMessageW(g_ui.join, BM_GETCHECK, 0, 0) == BST_CHECKED);
    int level = _wtoi(levelBuf);
    if (level <= 0) level = 9;

    WorkerArgs* wa = new WorkerArgs();
    wa->cfg.inPath = in;
    wa->cfg.outDir = out;
    wa->cfg.dictPath = dict;
    wa->cfg.joinFrames = join;
    wa->cfg.modeCompress = doCompress;
    wa->cfg.zstdLevel = level;

    g_ui.cancelFlag.store(false);
    EnableWindow(g_ui.start, FALSE);
    EnableWindow(g_ui.cancel, TRUE);

    DWORD tid;
    g_ui.hThread = CreateThread(nullptr, 0, WorkerProc, wa, 0, &tid);
    if (!g_ui.hThread) {
        AppendLog(L1("[ERRO] Falha criando thread de trabalho."));
        delete wa;
        EnableWindow(g_ui.start, TRUE);
        EnableWindow(g_ui.cancel, FALSE);
    }
}

static void CancelWork() {
    g_ui.cancelFlag.store(true);
    AppendLog(L1("Cancelando..."));
}

static void LayoutControls(RECT rc) {
    int pad = 8, x = pad, y = pad, w = rc.right - rc.left - pad * 2, btnW = 110, rowH = 24;

    MoveWindow(g_ui.inEdit, x, y, w - btnW - pad, rowH, TRUE);
    MoveWindow(g_ui.inBrowse, x + w - btnW, y, btnW, rowH, TRUE);
    y += rowH + pad;

    MoveWindow(g_ui.outEdit, x, y, w - btnW - pad, rowH, TRUE);
    MoveWindow(g_ui.outBrowse, x + w - btnW, y, btnW, rowH, TRUE);
    y += rowH + pad;

    MoveWindow(g_ui.dictEdit, x, y, w - btnW - pad, rowH, TRUE);
    MoveWindow(g_ui.dictBrowse, x + w - btnW, y, btnW, rowH, TRUE);
    y += rowH + pad;

    int half = (w - pad) / 2;
    MoveWindow(g_ui.join, x, y, half, rowH, TRUE);
    MoveWindow(g_ui.compress, x + half + pad, y, half - pad, rowH, TRUE);
    y += rowH + pad;

    MoveWindow(g_ui.levelEdit, x + half + pad, y, 80, rowH, TRUE);
    y += rowH + pad;

    MoveWindow(g_ui.start, x, y, 100, rowH, TRUE);
    MoveWindow(g_ui.cancel, x + 110, y, 100, rowH, TRUE);
    y += rowH + pad;

    MoveWindow(g_ui.prog, x, y, w, rowH, TRUE);
    y += rowH + pad;

    MoveWindow(g_ui.log, x, y, w, rc.bottom - rc.top - y - pad, TRUE);
}

static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: {
        INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_BAR_CLASSES | ICC_PROGRESS_CLASS };
        InitCommonControlsEx(&icc);
        HFONT hFont = (HFONT)GetStockObject(DEFAULT_GUI_FONT);

        g_ui.hWnd = hWnd;
        g_ui.inEdit = CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, 0, 0, 0, 0, hWnd, (HMENU)IDC_IN_EDIT, GetModuleHandleW(NULL), NULL);
        g_ui.inBrowse = CreateWindowW(L"BUTTON", L1("Entrada...").c_str(), WS_CHILD | WS_VISIBLE, 0, 0, 0, 0, hWnd, (HMENU)IDC_IN_BROWSE, GetModuleHandleW(NULL), NULL);
        g_ui.outEdit = CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, 0, 0, 0, 0, hWnd, (HMENU)IDC_OUT_EDIT, GetModuleHandleW(NULL), NULL);
        g_ui.outBrowse = CreateWindowW(L"BUTTON", L1("Pasta...").c_str(), WS_CHILD | WS_VISIBLE, 0, 0, 0, 0, hWnd, (HMENU)IDC_OUT_BROWSE, GetModuleHandleW(NULL), NULL);
        g_ui.dictEdit = CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, 0, 0, 0, 0, hWnd, (HMENU)IDC_DICT_EDIT, GetModuleHandleW(NULL), NULL);
        g_ui.dictBrowse = CreateWindowW(L"BUTTON", L1("Dicion\xE1rio...").c_str(), WS_CHILD | WS_VISIBLE, 0, 0, 0, 0, hWnd, (HMENU)IDC_DICT_BROWSE, GetModuleHandleW(NULL), NULL);
        g_ui.join = CreateWindowW(L"BUTTON", L1("Concatenar blocos em 1 arquivo (.joined)").c_str(), WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 0, 0, 0, 0, hWnd, (HMENU)IDC_JOIN, GetModuleHandleW(NULL), NULL);
        SendMessageW(g_ui.join, BM_SETCHECK, BST_CHECKED, 0);
        g_ui.compress = CreateWindowW(L"BUTTON", L1("Modo COMPRIMIR (pasta -> .zst)").c_str(), WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 0, 0, 0, 0, hWnd, (HMENU)IDC_COMPRESS, GetModuleHandleW(NULL), NULL);
        SendMessageW(g_ui.compress, BM_SETCHECK, BST_UNCHECKED, 0);
        g_ui.levelEdit = CreateWindowW(L"EDIT", L"9", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, 0, 0, 0, 0, hWnd, (HMENU)IDC_LEVEL_EDIT, GetModuleHandleW(NULL), NULL);
        g_ui.start = CreateWindowW(L"BUTTON", L1("Iniciar").c_str(), WS_CHILD | WS_VISIBLE, 0, 0, 0, 0, hWnd, (HMENU)IDC_START, GetModuleHandleW(NULL), NULL);
        g_ui.cancel = CreateWindowW(L"BUTTON", L1("Cancelar").c_str(), WS_CHILD | WS_VISIBLE | WS_DISABLED, 0, 0, 0, 0, hWnd, (HMENU)IDC_CANCEL, GetModuleHandleW(NULL), NULL);
        g_ui.prog = CreateWindowW(PROGRESS_CLASSW, L"", WS_CHILD | WS_VISIBLE, 0, 0, 0, 0, hWnd, (HMENU)IDC_PROGRESS, GetModuleHandleW(NULL), NULL);
        g_ui.log = CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_AUTOVSCROLL | ES_MULTILINE | ES_READONLY, 0, 0, 0, 0, hWnd, (HMENU)IDC_LOG, GetModuleHandleW(NULL), NULL);

        HWND a[] = {
            g_ui.inEdit, g_ui.inBrowse, g_ui.outEdit, g_ui.outBrowse,
            g_ui.dictEdit, g_ui.dictBrowse, g_ui.join, g_ui.compress,
            g_ui.levelEdit, g_ui.start, g_ui.cancel, g_ui.log
        };
        for (HWND c : a) {
            SendMessageW(c, WM_SETFONT, (WPARAM)hFont, TRUE);
        }
        AppendLog(L1("Pronto. Extrair (arquivo) ou Comprimir (pasta)."));
        break;
    }
    case WM_SIZE: {
        RECT rc;
        GetClientRect(hWnd, &rc);
        LayoutControls(rc);
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wParam);
        switch (id) {
        case IDC_IN_BROWSE: {
            bool doC = (SendMessageW(g_ui.compress, BM_GETCHECK, 0, 0) == BST_CHECKED);
            if (doC) {
                auto p = OpenFolderDialog(hWnd);
                if (!p.empty()) {
                    SetWindowTextW(g_ui.inEdit, p.c_str());
                    if (GetWindowTextLengthW(g_ui.outEdit) == 0) {
                        fs::path ip = p;
                        fs::path op = ip.parent_path() / (ip.stem().wstring() + L"_compressed");
                        SetWindowTextW(g_ui.outEdit, op.wstring().c_str());
                    }
                }
            }
            else {
                auto p = OpenFileDialog(hWnd);
                if (!p.empty()) {
                    SetWindowTextW(g_ui.inEdit, p.c_str());
                    if (GetWindowTextLengthW(g_ui.outEdit) == 0) {
                        fs::path ip = p;
                        fs::path op = ip.parent_path() / (ip.stem().wstring() + L"_extracted");
                        SetWindowTextW(g_ui.outEdit, op.wstring().c_str());
                    }
                }
            }
            break;
        }
        case IDC_OUT_BROWSE: {
            auto p = OpenFolderDialog(hWnd);
            if (!p.empty()) SetWindowTextW(g_ui.outEdit, p.c_str());
            break;
        }
        case IDC_DICT_BROWSE: {
            auto p = OpenFileDialog(hWnd);
            if (!p.empty()) SetWindowTextW(g_ui.dictEdit, p.c_str());
            break;
        }
        case IDC_START:
            StartWork();
            break;
        case IDC_CANCEL:
            CancelWork();
            break;
        default:
            break;
        }
        return 0;
    }
    case WM_APP_LOG: {
        std::unique_ptr<std::wstring> s((std::wstring*)lParam);
        if (s) AppendLog(*s);
        EnableWindow(g_ui.start, TRUE);
        EnableWindow(g_ui.cancel, FALSE);
        return 0;
    }
    case WM_APP_PROG: {
        int v = (int)wParam;
        SetProgress(v);
        std::unique_ptr<std::wstring> s((std::wstring*)lParam);
        if (s && !s->empty()) AppendLog(*s);
        return 0;
    }
    case WM_DESTROY: {
        if (g_ui.hThread) {
            g_ui.cancelFlag.store(true);
            WaitForSingleObject(g_ui.hThread, 2000);
            CloseHandle(g_ui.hThread);
            g_ui.hThread = nullptr;
        }
        PostQuitMessage(0);
        return 0;
    }
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

int APIENTRY wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int nCmd) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = L"ZstdMagicExtractorWnd";
    RegisterClassW(&wc);

    HWND hWnd = CreateWindowW(
        wc.lpszClassName,
        L1("ZSTD MAGIC v2 (Extrair/Comprimir) - Made by Rabatini Aka Luke").c_str(),
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 920, 640,
        nullptr, nullptr, hInst, nullptr
    );

    ShowWindow(hWnd, nCmd);
    UpdateWindow(hWnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    CoUninitialize();
    return 0;
}
