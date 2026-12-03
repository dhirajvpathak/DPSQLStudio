//
// main.cpp - the entire GUI, built on the raw Win32 API (no frameworks).
// Layout: object-browser tree on the left; SQL editor (top) and results
// list (bottom) on the right; a status bar along the bottom.
//
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <uxtheme.h>
#include <ole2.h>
#include <richedit.h>
#include <shlobj.h>
#include <wincrypt.h>
#include <dpapi.h>
#include <commdlg.h>
#include <gdiplus.h>
#include <cctype>
#include <cstring>
#include <map>
#include <unordered_map>
#include <set>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <algorithm>
#include <functional>
#include <thread>
#include <atomic>
#include <initializer_list>
#include <cmath>
#include "resource.h"
#include "Db.h"
#include "Formatters.h"

static const char *kClassName = "DPSQLStudioMain";

// ---- tabs: each tab owns its own editor + results grid ----
struct Tab {
    HWND    edit = nullptr, list = nullptr;
    WNDPROC editOld = nullptr, hdrOld = nullptr;
    QueryResult lastResult;
    std::string filePath;        // backing .sql file ("" = unsaved/new)
    std::string title = "Query"; // tab label
    bool        dirty = false;   // unsaved changes
};
static std::vector<Tab*> g_tabs;
static int  g_activeTab = -1;
static int  g_tabDragIdx = -1;       // tab being dragged (-1 = none)
static bool g_tabDragging = false;   // true once past the movement threshold
static int  g_tabDragX = 0;          // mouse-down x, to detect a real drag vs a click
static HWND g_hTabs = nullptr;       // the tab control
static const int kTabH = 24;
static const int kToolH = 36;          // toolbar height

static HWND  g_hMain, g_hTree, g_hEdit, g_hList, g_hStatus;
static HWND  g_hToolbar = nullptr;     // custom flat toolbar
static HFONT g_hUI = nullptr;          // Segoe UI for chrome
static WNDPROC g_tabsOldProc = nullptr;
static HWND  g_hOutput = nullptr;      // docked DBMS_OUTPUT pane
static const int kOutputH = 130;       // its height when visible
static ULONG_PTR g_gdiplusToken = 0;   // GDI+ runtime token

// ---- In-place cell editing + dirty-cell highlight ------------------------
static HFONT   g_hUIBold = nullptr;            // bold font for edited cells
static std::set<long long> g_dirtyCells;       // (item*100000+col) edited in this view

// ---- background export (grid -> file on a worker thread) ------------------
// Runs on an in-memory snapshot of the result, so it needs no DB connection and
// doesn't block the UI. One job at a time.
static std::thread            g_bgThread;
static std::atomic<bool>      g_bgRunning{false};
static std::atomic<bool>      g_bgCancel{false};
static std::atomic<long long> g_bgDone{0};
static long long              g_bgTotal = 0;
static std::string            g_bgFile;        // output path (also shown in status)
static std::string            g_bgResultMsg;   // final message (read only after join)
// Job parameters kept so the UI can relaunch after a "commit and retry".
static ConnectionInfo         g_bgConn;
static std::string            g_bgSql;
static std::vector<std::string>              g_bgCols;   // fallback: the visible grid
static std::vector<std::vector<std::string>> g_bgRows;
#define WM_BGEXPORT_DONE       (WM_APP + 41)
#define WM_BGEXPORT_NEEDCOMMIT (WM_APP + 42)
static const UINT_PTR kBgTimerId = 0xB6E0;
enum { ID_EXPORT_CSV_BG = 40300, ID_BG_CANCEL = 40301 };   // clear of snippet range 40060-40089
// Background import reuses the same single-job machinery; g_bgKind tells them apart.
static int g_bgKind = 0;   // 0 = export, 1 = import
static std::vector<std::pair<std::string, std::vector<std::vector<std::string>>>> g_bgImportChunks;
static bool        g_bgImportHasHeader = true;
static std::string g_bgImportSchema, g_bgImportPrefix;

// Bold = edited-but-not-yet-committed. Clear the highlight and repaint the grid
// (used on Commit, Rollback, and whenever a new statement runs).
static void clearDirtyHighlights()
{
    if (g_dirtyCells.empty()) return;
    g_dirtyCells.clear();
    if (g_hList) InvalidateRect(g_hList, nullptr, TRUE);
}
static HWND    g_cellEdit     = nullptr;       // the live in-place editor (0 or 1 at a time)
static WNDPROC g_cellEditOld  = nullptr;
static HWND    g_cellEditList = nullptr;
static int     g_cellEditItem = -1, g_cellEditSub = -1, g_cellEditCol = -1;
static std::string g_cellEditTable, g_cellEditColName, g_cellEditRowid, g_cellEditOrig;
static void commitCellEdit(bool save);         // fwd (used by showResult)
static std::string sqlLiteral(const std::string &v);   // fwd (value -> SQL literal)

// ---- Insert / delete rows ------------------------------------------------
// Command IDs (defined here, not in resource.h, since the grid context menu is
// built at runtime - values are well clear of the resource ID range).
enum { ID_ROW_INSERT = 40021, ID_ROW_DELETE = 40022, ID_ROW_SAVENEW = 40023 };
// At most one unsaved new row at a time, always the last grid row.
static bool g_newRowActive = false;
static int  g_newRowIndex  = -1;
static std::string g_lastResultSql;            // SQL of the displayed SELECT (for refresh)
static bool g_pendingRefresh = false;          // set after an in-place LOB update

// ---- Theming -------------------------------------------------------------
struct Theme {
    bool     dark;
    COLORREF winBg, ctlBg, text;
    COLORREF gridBg, gridAlt, gridText;
    COLORREF treeBg;
    COLORREF editorBg, editorFg, kwColor;
    COLORREF tabBg, tabActive, accent;
};
// Curated theme set: 2 light, 3 dark, 1 high-contrast.
// 0 Modern Light, 1 GitHub Light, 2 Dark (VS Code), 3 Midnight (DPSQLStudio),
// 4 One Dark, 5 High Contrast.
static const Theme kThemes[] = {
    // Modern Light
    { false, RGB(245,246,248), RGB(255,255,255), RGB(28,30,34),
      RGB(255,255,255), RGB(244,247,250), RGB(28,30,34),
      RGB(250,251,252),
      RGB(255,255,255), RGB(28,30,34), RGB(20,100,200),
      RGB(236,239,243), RGB(255,255,255), RGB(20,100,200) },
    // GitHub Light
    { false, RGB(246,248,250), RGB(255,255,255), RGB(36,41,47),
      RGB(255,255,255), RGB(246,248,250), RGB(36,41,47),
      RGB(255,255,255),
      RGB(255,255,255), RGB(36,41,47), RGB(207,34,46),
      RGB(246,248,250), RGB(255,255,255), RGB(9,105,218) },
    // Dark (VS Code)
    { true, RGB(45,45,48), RGB(30,30,30), RGB(220,220,220),
      RGB(30,30,30), RGB(45,45,48), RGB(220,220,220),
      RGB(37,37,38),
      RGB(30,30,30), RGB(220,220,220), RGB(86,156,214),
      RGB(45,45,48), RGB(30,30,30), RGB(0,122,204) },
    // Midnight (DPSQLStudio) -- high-contrast slate from the mockup
    { true, RGB(19,22,27), RGB(26,30,37), RGB(231,234,240),
      RGB(26,30,37), RGB(31,38,48), RGB(231,234,240),
      RGB(26,30,37),
      RGB(26,30,37), RGB(231,234,240), RGB(122,162,247),
      RGB(19,22,27), RGB(26,30,37), RGB(91,141,239) },
    // One Dark
    { true, RGB(40,44,52), RGB(33,37,43), RGB(200,207,220),
      RGB(33,37,43), RGB(44,49,58), RGB(200,207,220),
      RGB(40,44,52),
      RGB(40,44,52), RGB(200,207,220), RGB(198,120,221),
      RGB(33,37,43), RGB(40,44,52), RGB(97,175,239) },
    // Solarized Light (extra-contrast text for sharpness)
    { false, RGB(238,232,213), RGB(253,246,227), RGB(40,54,60),
      RGB(253,246,227), RGB(238,232,213), RGB(40,54,60),
      RGB(253,246,227),
      RGB(253,246,227), RGB(34,48,54), RGB(38,139,210),
      RGB(238,232,213), RGB(253,246,227), RGB(42,161,152) },
    // Solarized Dark (extra-contrast text for sharpness)
    { true, RGB(0,43,54), RGB(7,54,66), RGB(190,200,200),
      RGB(0,43,54), RGB(7,54,66), RGB(200,210,210),
      RGB(0,43,54),
      RGB(0,43,54), RGB(196,206,206), RGB(80,160,235),
      RGB(7,54,66), RGB(0,43,54), RGB(42,161,152) },
    // High Contrast (black / white / yellow)
    { true, RGB(0,0,0), RGB(0,0,0), RGB(255,255,255),
      RGB(0,0,0), RGB(20,20,20), RGB(255,255,255),
      RGB(0,0,0),
      RGB(0,0,0), RGB(255,255,255), RGB(255,255,0),
      RGB(20,20,20), RGB(0,0,0), RGB(255,255,0) },
};
static const int kThemeCount = (int)(sizeof(kThemes) / sizeof(kThemes[0]));
static int    g_themeIdx = 0;
static Theme  g_theme = kThemes[0];
static COLORREF g_connColor = CLR_NONE;   // per-connection accent tint (CLR_NONE = off)
static HBRUSH g_ctlBrush = nullptr;    // brush for WM_CTLCOLOR (control bg)
static HBRUSH g_winBrush = nullptr;    // brush for window bg
static HBRUSH g_editBrush = nullptr;   // brush for edit/listbox bg in dialogs

// ---- Connection pool (multi-connection foundation - Phase 1) ---------------
// Database connections live in a pool of heap-allocated Db objects so several
// can be open at once. g_db routes to the ACTIVE slot. Db owns raw OCI handles
// and must never be copied/moved, so slots are heap pointers. With a single
// connection this behaves exactly as before; Phase 2 adds the UI to open,
// switch and close additional connections.
struct ConnSlot {
    Db             *db;
    ConnectionInfo  info;          // how this slot connected
    std::string     name;          // display name, shown in the Connections menu
    bool            uncommitted = false;   // this connection's uncommitted-changes flag
    ConnSlot() : db(new Db()) {}
};
static std::vector<ConnSlot*> g_connSlots = { new ConnSlot() };
static int g_activeSlot = 0;
#define g_db (*g_connSlots[g_activeSlot]->db)

static void setStatus(const char *text);   // fwd (defined later)

// ---- Deferred commit for in-place edits ----------------------------------
// In-place edits (cell edit, image Replace/attach, CLOB save) do NOT commit
// immediately, even if Autocommit is on - they stay pending until the user
// presses F6 (Commit) or F7 (Rollback). The title bar shows when changes are
// pending. Within the session the grid still shows the edits (read-your-writes),
// so a Replace is visible right away and either persists on Commit or reverts
// on Rollback.
// Per-connection uncommitted-changes flag (routes to the active slot).
#define g_uncommitted (g_connSlots[g_activeSlot]->uncommitted)
static void updateTitle();                  // fwd (defined after g_conn)

static bool deferredBlob(const std::string &sql, const std::vector<unsigned char> &bytes)
{
    bool prev = g_db.autoCommit();
    g_db.setAutoCommit(false);
    bool ok = g_db.execWithBlob(sql, bytes);
    g_db.setAutoCommit(prev);
    if (ok && g_db.lastAffected() > 0) { g_uncommitted = true; updateTitle(); }
    return ok;
}
static bool deferredClob(const std::string &sql, const std::string &text)
{
    bool prev = g_db.autoCommit();
    g_db.setAutoCommit(false);
    bool ok = g_db.execWithClob(sql, text);
    g_db.setAutoCommit(prev);
    if (ok && g_db.lastAffected() > 0) { g_uncommitted = true; updateTitle(); }
    return ok;
}
// Run a plain DML statement (INSERT/DELETE) deferred (no commit). Returns the
// QueryResult so callers can read .ok / .rowsAffected / .message.
static QueryResult deferredExec(const std::string &sql)
{
    bool prev = g_db.autoCommit();
    g_db.setAutoCommit(false);
    QueryResult r = g_db.execute(sql);
    g_db.setAutoCommit(prev);
    if (r.ok && r.rowsAffected > 0) { g_uncommitted = true; updateTitle(); }
    return r;
}

// ---- BLOB image viewer (modal dialog, GDI+) -----------------------------
static void saveBlobToFile(HWND hwnd, const std::vector<unsigned char> &bytes,
                           const std::string &suggestedName = ""); // fwd
static bool loadFileBytes(const std::string &path, std::vector<unsigned char> &out);   // fwd
static bool clipboardImagePng(std::vector<unsigned char> &out);                        // fwd
struct ImgView {
    const std::vector<unsigned char> *bytes;
    Gdiplus::Bitmap *bmp;
    std::string table, col, rowid;   // for in-place Replace (empty = not editable)
    std::string saveName;            // suggested download filename (from FILE_NAME/MIME)
};

static void printImage(HWND owner, Gdiplus::Bitmap *bmp)
{
    if (!bmp) return;
    PRINTDLGA pd; ZeroMemory(&pd, sizeof(pd));
    pd.lStructSize = sizeof(pd); pd.hwndOwner = owner;
    pd.Flags = PD_RETURNDC | PD_NOPAGENUMS | PD_NOSELECTION;
    if (!PrintDlgA(&pd)) return;
    HDC dc = pd.hDC;
    if (dc) {
        DOCINFOA di; ZeroMemory(&di, sizeof(di));
        di.cbSize = sizeof(di); di.lpszDocName = "DPSQLStudio Image";
        if (StartDocA(dc, &di) > 0) {
            if (StartPage(dc) > 0) {
                int pw = GetDeviceCaps(dc, HORZRES), ph = GetDeviceCaps(dc, VERTRES);
                int iw = (int)bmp->GetWidth(), ih = (int)bmp->GetHeight();
                double s = (double)pw / iw; if ((double)ph / ih < s) s = (double)ph / ih;
                int dw = (int)(iw * s), dh = (int)(ih * s);
                Gdiplus::Graphics g(dc);
                g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
                g.DrawImage(bmp, 0, 0, dw, dh);
                EndPage(dc);
            }
            EndDoc(dc);
        }
        DeleteDC(dc);
    }
    if (pd.hDevMode)  GlobalFree(pd.hDevMode);
    if (pd.hDevNames) GlobalFree(pd.hDevNames);
}

static INT_PTR CALLBACK ImgViewDlgProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_INITDIALOG: {
        SetWindowLongPtr(dlg, GWLP_USERDATA, (LONG_PTR)lp);
        ImgView *iv = (ImgView *)lp;
        if (iv && iv->bmp) {
            char t[64]; wsprintfA(t, "Image Viewer  -  %d x %d",
                                  (int)iv->bmp->GetWidth(), (int)iv->bmp->GetHeight());
            SetWindowTextA(dlg, t);
        }
        return TRUE;
    }
    case WM_SIZE: {
        RECT rc; GetClientRect(dlg, &rc);
        int by = rc.bottom - 22, bx = rc.right - 56;
        MoveWindow(GetDlgItem(dlg, IDCANCEL),      bx,       by, 50, 16, TRUE);
        MoveWindow(GetDlgItem(dlg, IDC_IV_SAVE),   bx - 56,  by, 50, 16, TRUE);
        MoveWindow(GetDlgItem(dlg, IDC_IV_UPDATE), bx - 112, by, 54, 16, TRUE);
        InvalidateRect(dlg, nullptr, TRUE);
        return TRUE;
    }
    case WM_ERASEBKGND: {
        HDC dc = (HDC)wp; RECT rc; GetClientRect(dlg, &rc);
        HBRUSH b = CreateSolidBrush(RGB(40, 40, 40));
        FillRect(dc, &rc, b); DeleteObject(b);
        return 1;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(dlg, &ps);
        RECT rc; GetClientRect(dlg, &rc);
        int areaH = rc.bottom - 28;
        ImgView *iv = (ImgView *)GetWindowLongPtr(dlg, GWLP_USERDATA);
        if (iv && iv->bmp && areaH > 10) {
            Gdiplus::Graphics g(dc);
            int iw = (int)iv->bmp->GetWidth(), ih = (int)iv->bmp->GetHeight();
            int cw = rc.right;
            double s = (double)cw / iw; if ((double)areaH / ih < s) s = (double)areaH / ih;
            if (s > 1.0) s = 1.0;
            int dw = (int)(iw * s), dh = (int)(ih * s);
            g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
            g.DrawImage(iv->bmp, (cw - dw) / 2, (areaH - dh) / 2, dw, dh);
        }
        EndPaint(dlg, &ps);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_IV_UPDATE) {
            ImgView *iv = (ImgView *)GetWindowLongPtr(dlg, GWLP_USERDATA);
            if (!iv || iv->table.empty() || iv->rowid.empty()) {
                std::string why = "This image can't be updated.\n\n";
                why += "table = '" + (iv ? iv->table : std::string()) + "'\n";
                why += "ROWID = '" + (iv ? iv->rowid : std::string()) + "'\n\n";
                why += "Both must be non-empty. ROWID is captured only for a simple\n"
                       "single-table SELECT (no joins or expression columns).";
                MessageBoxA(dlg, why.c_str(), "Replace", MB_ICONWARNING);
                return TRUE;
            }
            HMENU m = CreatePopupMenu();
            AppendMenuA(m, MF_STRING, 1, "From File...");
            AppendMenuA(m, MF_STRING, 2, "From Clipboard");
            RECT rc; GetWindowRect(GetDlgItem(dlg, IDC_IV_UPDATE), &rc);
            // Win32 requires the owner be the foreground window or TrackPopupMenu
            // can be silently dismissed (returns 0) -> the action appears to do nothing.
            SetForegroundWindow(dlg);
            int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_LEFTBUTTON, rc.left, rc.bottom, 0, dlg, nullptr);
            PostMessageA(dlg, WM_NULL, 0, 0);   // flush, per TrackPopupMenu docs
            DestroyMenu(m);
            std::vector<unsigned char> nb;
            if (cmd == 1) {
                char path[MAX_PATH] = "";
                OPENFILENAMEA ofn; ZeroMemory(&ofn, sizeof(ofn));
                ofn.lStructSize = sizeof(ofn); ofn.hwndOwner = dlg;
                ofn.lpstrFilter = "Images\0*.png;*.jpg;*.jpeg;*.gif;*.bmp\0All files\0*.*\0";
                ofn.lpstrFile = path; ofn.nMaxFile = MAX_PATH;
                ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
                if (GetOpenFileNameA(&ofn)) loadFileBytes(path, nb);
            } else if (cmd == 2) {
                clipboardImagePng(nb);
            } else return TRUE;
            if (nb.empty()) { MessageBoxA(dlg, "No image loaded.", "Replace", MB_ICONWARNING); return TRUE; }
            std::string sql = "UPDATE " + iv->table + " SET " + iv->col +
                              " = :img WHERE ROWID = '" + iv->rowid + "'";
            if (deferredBlob(sql, nb)) {
                if (g_db.lastAffected() > 0) {
                    MessageBoxA(dlg, (std::to_string(g_db.lastAffected()) +
                        " row(s) updated. Re-run the query to see the new image.").c_str(),
                        "Replace", MB_ICONINFORMATION);
                    g_pendingRefresh = true;
                    EndDialog(dlg, 0);
                } else {
                    // Statement ran but matched no row: almost always a stale/empty
                    // ROWID or a mis-parsed table. Surface it instead of faking success.
                    MessageBoxA(dlg, ("0 rows updated - the row could not be matched.\n\n"
                        "SQL that ran:\n" + sql).c_str(), "Replace", MB_ICONWARNING);
                }
            } else {
                MessageBoxA(dlg, ("Failed: " + g_db.lastError() +
                    "\n\nSQL that ran:\n" + sql).c_str(), "Replace", MB_ICONERROR);
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_IV_SAVE) {
            ImgView *iv = (ImgView *)GetWindowLongPtr(dlg, GWLP_USERDATA);
            if (iv && iv->bytes) saveBlobToFile(dlg, *iv->bytes, iv->saveName);
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL || LOWORD(wp) == IDOK) { EndDialog(dlg, 0); return TRUE; }
        break;
    }
    return FALSE;
}

// Returns false if the bytes are not a recognizable image (caller offers save).
static bool openImageViewer(const std::vector<unsigned char> &bytes,
                            const std::string &table = "", const std::string &col = "",
                            const std::string &rowid = "", const std::string &saveName = "")
{
    if (bytes.empty()) return false;
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
    if (!hg) return false;
    void *pmem = GlobalLock(hg);
    memcpy(pmem, bytes.data(), bytes.size());
    GlobalUnlock(hg);
    IStream *stream = nullptr;
    if (CreateStreamOnHGlobal(hg, TRUE, &stream) != S_OK) { GlobalFree(hg); return false; }
    Gdiplus::Bitmap *bmp = Gdiplus::Bitmap::FromStream(stream);
    stream->Release();
    if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok) { delete bmp; return false; }

    ImgView iv{ &bytes, bmp, table, col, rowid, saveName };
    DialogBoxParamA(GetModuleHandle(nullptr), MAKEINTRESOURCEA(IDD_IMGVIEW),
                    g_hMain, ImgViewDlgProc, (LPARAM)&iv);   // modal: blocks app
    delete bmp;
    return true;
}

// Save raw BLOB bytes to a file the user chooses (preserves the original format).
// suggestedName seeds the dialog's filename (from the row's FILE_NAME/MIME_TYPE).
static void saveBlobToFile(HWND hwnd, const std::vector<unsigned char> &bytes,
                           const std::string &suggestedName)
{
    if (bytes.empty()) { setStatus("Empty BLOB - nothing to save."); return; }
    char path[MAX_PATH] = "blob_value.bin";
    if (!suggestedName.empty()) {
        strncpy(path, suggestedName.c_str(), MAX_PATH - 1);
        path[MAX_PATH - 1] = 0;
    }
    OPENFILENAMEA ofn; ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn); ofn.hwndOwner = hwnd;
    ofn.lpstrFilter = "All files\0*.*\0";
    ofn.lpstrFile = path; ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_OVERWRITEPROMPT;
    if (!GetSaveFileNameA(&ofn)) return;
    FILE *f = fopen(path, "wb");
    if (!f) { setStatus("Could not open file for writing."); return; }
    fwrite(bytes.data(), 1, bytes.size(), f);
    fclose(f);
    setStatus(("Saved " + std::to_string(bytes.size()) + " bytes to " + path).c_str());
}

// ---- Image source helpers (for inserting BLOBs) -------------------------
static std::vector<unsigned char> g_blobInsBytes;   // staged image to insert

static int getEncoderClsid(const WCHAR *mime, CLSID *clsid)
{
    UINT num = 0, size = 0;
    Gdiplus::GetImageEncodersSize(&num, &size);
    if (size == 0) return -1;
    Gdiplus::ImageCodecInfo *info = (Gdiplus::ImageCodecInfo *)malloc(size);
    if (!info) return -1;
    Gdiplus::GetImageEncoders(num, size, info);
    int found = -1;
    for (UINT i = 0; i < num; ++i)
        if (wcscmp(info[i].MimeType, mime) == 0) { *clsid = info[i].Clsid; found = (int)i; break; }
    free(info);
    return found;
}

static bool loadFileBytes(const std::string &path, std::vector<unsigned char> &out)
{
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return false; }
    out.resize((size_t)n);
    size_t rd = fread(out.data(), 1, (size_t)n, f);
    fclose(f);
    out.resize(rd);
    return rd > 0;
}

// Grab an image from the clipboard and encode it as PNG bytes.
static bool clipboardImagePng(std::vector<unsigned char> &out)
{
    if (!IsClipboardFormatAvailable(CF_BITMAP)) return false;
    if (!OpenClipboard(g_hMain)) return false;
    HBITMAP hbm = (HBITMAP)GetClipboardData(CF_BITMAP);
    bool ok = false;
    if (hbm) {
        Gdiplus::Bitmap bmp(hbm, nullptr);
        if (bmp.GetLastStatus() == Gdiplus::Ok) {
            IStream *s = nullptr;
            if (CreateStreamOnHGlobal(nullptr, TRUE, &s) == S_OK) {
                CLSID clsid;
                if (getEncoderClsid(L"image/png", &clsid) >= 0 &&
                    bmp.Save(s, &clsid, nullptr) == Gdiplus::Ok) {
                    STATSTG st; ZeroMemory(&st, sizeof(st));
                    s->Stat(&st, STATFLAG_NONAME);
                    ULONG sz = (ULONG)st.cbSize.QuadPart;
                    LARGE_INTEGER li; li.QuadPart = 0;
                    s->Seek(li, STREAM_SEEK_SET, nullptr);
                    out.resize(sz);
                    ULONG rd = 0; s->Read(out.data(), sz, &rd);
                    out.resize(rd); ok = rd > 0;
                }
                s->Release();
            }
        }
    }
    CloseClipboard();
    return ok;
}

// ---- Charts (GDI+) ------------------------------------------------------
struct ChartSpec {
    int type = 0;                       // 0 bar 1 line 2 pie 3 scatter 4 area
    std::string title;
    std::vector<std::string> labels;    // category (X) text
    std::vector<double>      values;    // value (Y)
    std::vector<double>      xnum;      // numeric X (for scatter)
};

static const Gdiplus::Color kChartPalette[] = {
    Gdiplus::Color(255, 30, 110, 200),  Gdiplus::Color(255, 220, 120, 30),
    Gdiplus::Color(255, 60, 170, 90),   Gdiplus::Color(255, 200, 60, 70),
    Gdiplus::Color(255, 150, 100, 200), Gdiplus::Color(255, 120, 120, 120),
    Gdiplus::Color(255, 230, 180, 40),  Gdiplus::Color(255, 80, 180, 200),
};

static std::wstring toW(const std::string &s) { return std::wstring(s.begin(), s.end()); }

static void drawChart(Gdiplus::Graphics &g, int cw, int ch, ChartSpec *s)
{
    using namespace Gdiplus;
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.Clear(Color(255, 255, 255, 255));
    Font   fTitle(L"Segoe UI", 11, FontStyleBold);
    Font   fLbl(L"Segoe UI", 8);
    SolidBrush black(Color(255, 30, 30, 30));
    StringFormat sf; sf.SetAlignment(StringAlignmentCenter);

    g.DrawString(toW(s->title).c_str(), -1, &fTitle,
                 RectF(0, 6, (REAL)cw, 20), &sf, &black);

    if (s->values.empty()) return;
    const int mL = 54, mR = 20, mT = 32, mB = 42;
    int pw = cw - mL - mR, phh = ch - mT - mB;
    if (pw < 10 || phh < 10) return;
    double maxV = s->values[0], minV = s->values[0];
    for (double v : s->values) { if (v > maxV) maxV = v; if (v < minV) minV = v; }
    if (minV > 0) minV = 0; if (maxV < 0) maxV = 0;
    if (maxV == minV) maxV = minV + 1;
    int n = (int)s->values.size();

    Pen axis(Color(255, 120, 120, 120));
    auto Y = [&](double v) { return (REAL)(mT + phh - (v - minV) / (maxV - minV) * phh); };

    // ---- PIE ----
    if (s->type == 2) {
        double sum = 0; for (double v : s->values) sum += (v < 0 ? -v : v);
        if (sum <= 0) return;
        REAL d = (REAL)((phh < pw ? phh : pw));
        REAL cx = (REAL)mL, cy = (REAL)mT;
        RectF box(cx, cy, d, d);
        REAL start = -90;
        for (int i = 0; i < n; ++i) {
            REAL sweep = (REAL)((s->values[i] < 0 ? -s->values[i] : s->values[i]) / sum * 360.0);
            SolidBrush b(kChartPalette[i % 8]);
            g.FillPie(&b, box, start, sweep);
            start += sweep;
        }
        REAL ly = (REAL)mT;                                 // legend
        for (int i = 0; i < n; ++i) {
            SolidBrush b(kChartPalette[i % 8]);
            g.FillRectangle(&b, (REAL)(mL + d + 16), ly, 10.0f, 10.0f);
            std::string lab = (i < (int)s->labels.size() ? s->labels[i] : "");
            g.DrawString(toW(lab).c_str(), -1, &fLbl,
                         PointF((REAL)(mL + d + 30), ly), &black);
            ly += 16;
        }
        return;
    }

    // axes for the cartesian charts
    g.DrawLine(&axis, mL, mT, mL, mT + phh);
    g.DrawLine(&axis, mL, mT + phh, mL + pw, mT + phh);
    REAL zeroY = Y(0);
    if (minV < 0) g.DrawLine(&axis, (REAL)mL, zeroY, (REAL)(mL + pw), zeroY);

    if (s->type == 0) {                                     // BAR
        REAL slot = (REAL)pw / n;
        REAL bw = slot * 0.7f;
        for (int i = 0; i < n; ++i) {
            REAL x = mL + slot * i + (slot - bw) / 2;
            REAL yv = Y(s->values[i]);
            REAL y0 = Y(0);
            REAL top = (yv < y0 ? yv : y0), hgt = (REAL)fabs(yv - y0);
            SolidBrush b(kChartPalette[i % 8]);
            g.FillRectangle(&b, x, top, bw, hgt);
        }
    }
    else if (s->type == 1 || s->type == 4) {                // LINE / AREA
        std::vector<PointF> pts;
        for (int i = 0; i < n; ++i) {
            REAL x = (n == 1) ? (REAL)(mL + pw / 2) : (REAL)(mL + (REAL)pw * i / (n - 1));
            pts.push_back(PointF(x, Y(s->values[i])));
        }
        if (s->type == 4 && n >= 2) {                       // area fill
            std::vector<PointF> poly = pts;
            poly.push_back(PointF(pts.back().X, Y(0)));
            poly.push_back(PointF(pts.front().X, Y(0)));
            SolidBrush fillb(Color(90, 30, 110, 200));
            g.FillPolygon(&fillb, poly.data(), (int)poly.size());
        }
        Pen line(kChartPalette[0], 2);
        if (n >= 2) g.DrawLines(&line, pts.data(), (int)pts.size());
        SolidBrush dot(kChartPalette[0]);
        for (auto &pp : pts) g.FillEllipse(&dot, pp.X - 3, pp.Y - 3, 6.0f, 6.0f);
    }
    else if (s->type == 3) {                                // SCATTER
        double xmin = s->xnum.empty() ? 0 : s->xnum[0], xmax = xmin;
        for (double xv : s->xnum) { if (xv < xmin) xmin = xv; if (xv > xmax) xmax = xv; }
        if (xmax == xmin) xmax = xmin + 1;
        SolidBrush dot(kChartPalette[0]);
        for (int i = 0; i < n; ++i) {
            double xv = (i < (int)s->xnum.size()) ? s->xnum[i] : i;
            REAL x = (REAL)(mL + (xv - xmin) / (xmax - xmin) * pw);
            g.FillEllipse(&dot, x - 3, Y(s->values[i]) - 3, 6.0f, 6.0f);
        }
    }

    // X labels (skip some if crowded), for non-scatter
    if (s->type != 3) {
        int step = (n > 12) ? (n / 12 + 1) : 1;
        REAL slot = (REAL)pw / n;
        for (int i = 0; i < n; i += step) {
            std::string lab = (i < (int)s->labels.size() ? s->labels[i] : "");
            if (lab.size() > 10) lab = lab.substr(0, 10);
            REAL x = (s->type == 0) ? (mL + slot * i + slot / 2)
                   : ((n == 1) ? (REAL)(mL + pw / 2) : (REAL)(mL + (REAL)pw * i / (n - 1)));
            RectF r(x - 30, (REAL)(mT + phh + 4), 60, 16);
            g.DrawString(toW(lab).c_str(), -1, &fLbl, r, &sf, &black);
        }
    }
    // Y axis min/max labels
    StringFormat rsf; rsf.SetAlignment(StringAlignmentFar);
    char hi[32], lo[32];
    wsprintfA(hi, "%d", (int)maxV); wsprintfA(lo, "%d", (int)minV);
    g.DrawString(toW(hi).c_str(), -1, &fLbl, RectF(0, (REAL)mT - 6, (REAL)mL - 4, 14), &rsf, &black);
    g.DrawString(toW(lo).c_str(), -1, &fLbl, RectF(0, (REAL)(mT + phh) - 6, (REAL)mL - 4, 14), &rsf, &black);
}

// Render the chart to an off-screen bitmap and save it as PNG/BMP/JPEG.
// (getEncoderClsid is defined earlier and reused here.)
static void saveChartImage(HWND hwnd, ChartSpec *s)
{
    if (!s) return;
    RECT rc; GetClientRect(hwnd, &rc);
    int W = rc.right  > 0 ? rc.right  : 640;
    int H = rc.bottom > 0 ? rc.bottom : 460;

    std::string base = s->title;
    for (auto &c : base)
        if (c=='\\'||c=='/'||c==':'||c=='*'||c=='?'||c=='"'||c=='<'||c=='>'||c=='|') c = '_';
    char path[MAX_PATH] = "";
    strncpy(path, (base + ".png").c_str(), sizeof(path) - 1);

    OPENFILENAMEA ofn; ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = hwnd;
    ofn.lpstrFilter = "PNG image (*.png)\0*.png\0BMP image (*.bmp)\0*.bmp\0JPEG image (*.jpg)\0*.jpg;*.jpeg\0";
    ofn.lpstrFile   = path; ofn.nMaxFile = sizeof(path);
    ofn.lpstrDefExt = "png";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!GetSaveFileNameA(&ofn)) return;

    std::string p = path;
    auto endsWith = [&](const char *ext) {
        size_t n = strlen(ext);
        return p.size() >= n && _stricmp(p.c_str() + p.size() - n, ext) == 0;
    };
    const WCHAR *mime = L"image/png";
    if (endsWith(".bmp")) mime = L"image/bmp";
    else if (endsWith(".jpg") || endsWith(".jpeg")) mime = L"image/jpeg";

    Gdiplus::Bitmap bmp(W, H, PixelFormat32bppARGB);
    {
        Gdiplus::Graphics g(&bmp);
        g.Clear(Gdiplus::Color(255, 255, 255, 255));
        drawChart(g, W, H, s);
    }
    CLSID clsid;
    if (getEncoderClsid(mime, &clsid) < 0) {
        MessageBoxA(hwnd, "Image encoder not available on this system.", "Save Chart", MB_ICONERROR);
        return;
    }
    int n = MultiByteToWideChar(CP_ACP, 0, p.c_str(), -1, nullptr, 0);
    std::wstring wpath(n > 0 ? n - 1 : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_ACP, 0, p.c_str(), -1, &wpath[0], n);
    if (bmp.Save(wpath.c_str(), &clsid, nullptr) != Gdiplus::Ok)
        MessageBoxA(hwnd, "Could not save the image.", "Save Chart", MB_ICONERROR);
}

static LRESULT CALLBACK ChartWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(hwnd, &ps);
        RECT rc; GetClientRect(hwnd, &rc);
        // double-buffer to avoid flicker
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bm = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HBITMAP ob = (HBITMAP)SelectObject(mem, bm);
        {
            Gdiplus::Graphics g(mem);
            ChartSpec *s = (ChartSpec *)GetWindowLongPtr(hwnd, GWLP_USERDATA);
            if (s) drawChart(g, rc.right, rc.bottom, s);
        }
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, ob); DeleteObject(bm); DeleteDC(mem);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SIZE: InvalidateRect(hwnd, nullptr, FALSE); return 0;
    case WM_RBUTTONUP: {
        HMENU m = CreatePopupMenu();
        AppendMenuA(m, MF_STRING, 1, "Save as image...\tCtrl+S");
        POINT pt; GetCursorPos(&pt);
        int sel = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
        DestroyMenu(m);
        if (sel == 1) saveChartImage(hwnd, (ChartSpec *)GetWindowLongPtr(hwnd, GWLP_USERDATA));
        return 0;
    }
    case WM_KEYDOWN:
        if (wp == 'S' && (GetKeyState(VK_CONTROL) & 0x8000)) {
            saveChartImage(hwnd, (ChartSpec *)GetWindowLongPtr(hwnd, GWLP_USERDATA));
            return 0;
        }
        break;
    case WM_DESTROY: {
        ChartSpec *s = (ChartSpec *)GetWindowLongPtr(hwnd, GWLP_USERDATA);
        delete s; SetWindowLongPtr(hwnd, GWLP_USERDATA, 0);
        return 0;
    }
    }
    return DefWindowProc(hwnd, msg, wp, lp);
}

static void openChartWindow(ChartSpec *spec)
{
    static bool regd = false;
    HINSTANCE hInst = GetModuleHandle(nullptr);
    if (!regd) {
        WNDCLASSA wc; ZeroMemory(&wc, sizeof(wc));
        wc.lpfnWndProc   = ChartWndProc;
        wc.hInstance     = hInst;
        wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
        wc.lpszClassName = "DPChart";
        wc.hIcon         = LoadIconA(hInst, MAKEINTRESOURCEA(IDI_APPICON));
        RegisterClassA(&wc);
        regd = true;
    }
    std::string caption = spec->title + "   -   right-click or Ctrl+S to save";
    HWND w = CreateWindowExA(0, "DPChart", caption.c_str(),
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT, 640, 460,
        nullptr, nullptr, hInst, nullptr);
    SetWindowLongPtr(w, GWLP_USERDATA, (LONG_PTR)spec);
    InvalidateRect(w, nullptr, TRUE);
}


static HWND  g_hFilter = nullptr;                       // object-name filter box
static HWND  g_hFilterType = nullptr;                   // object-type selector (per-type search)
static std::vector<std::vector<std::string>> g_objCache; // per-category names

// ---- resizable panes ----
static int    g_treeW     = 200;    // width of the left (browser) pane, px
static int    g_connH     = 96;     // height of the docked connections panel, px
static bool   g_dragC     = false;  // dragging the connections-panel divider
static double g_editRatio = 0.40;   // editor height as fraction of work area
static int    g_paneMode  = 0;      // 0 normal, 1 editor maximized, 2 results maximized
static bool   g_dragV     = false;  // dragging the tree | work divider
static bool   g_dragH     = false;  // dragging the editor / results divider
static bool   g_dragO     = false;  // dragging the results / output divider
static int    g_outputH   = 130;    // DBMS_OUTPUT pane height, px (resizable)
static bool   g_outputFloating = false;    // messages pane undocked into a floating window
static HWND   g_hOutputFloat   = nullptr;  // the floating frame (when undocked)
static const int kGutter  = 6;      // splitter thickness, px
static std::vector<std::string> g_recent;        // recently opened/saved .sql paths
static HMENU g_hRecentMenu = nullptr;            // the "Recent Files" submenu
static const int kMaxRecent = 8;
enum { ID_RECENT_BASE = 40050 };
static void pushRecent(const std::string &path); // fwd
static std::vector<std::string> g_snippets;      // snippet file paths (workspace\snippets\*.sql)
static HMENU g_hSnippetMenu = nullptr;           // the "Snippets" submenu (Query menu)
static const int kMaxSnip = 30;
enum { ID_SNIP_BASE = 40060 };
enum { ID_BSNIP_BASE = 40100 };   // built-in DBA snippets (always available)
enum { ID_CONN_BASE  = 40200 };   // dynamic "Connections" menu entries (switch active)
static HMENU g_hConnMenu = nullptr;              // the "Connections" top-level menu
static HWND  g_hConnList = nullptr;              // optional docked connections list (left pane)
static const int kMaxConns = 16;                 // open connections cap
// These are defined much later; the snippet helpers below need them early.
static bool promptText(HWND owner, const std::string &prompt,
                       const std::string &initial, std::string &out);
static std::string trimStr(const std::string &s);
static HWND  g_hGutter = nullptr;   // line-number strip left of the active editor
static HWND  g_hCharBar = nullptr;  // character-count bar overlaid on the editor
static HWND  g_hMsgClose  = nullptr; // close 'X' overlaid on the docked Messages pane
static HWND  g_hConnClose = nullptr; // close 'X' overlaid on the docked Connections panel
enum { ID_MSGPANE_CLOSE = 4201, ID_CONNPANE_CLOSE = 4202 };  // runtime button command ids
static void  applyEditorFont();     // fwd (zoom)
static void  applyWordWrap();       // fwd
static void  updateCharCount();     // fwd
static HFONT g_hMono = nullptr;
// g_conn routes to the ACTIVE connection's info (see the connection pool above).
#define g_conn (g_connSlots[g_activeSlot]->info)

// Rebuild the window title: connection state + a pending-changes marker.
static void updateTitle()
{
    std::string t = "DPSQLStudio v0.1.0 (Beta)";
    if (g_db.isConnected())
        t += " - " + g_conn.user + "@" +
             (g_conn.tnsName.empty() ? g_conn.service : g_conn.tnsName);
    if (g_uncommitted)
        t += "     *  UNCOMMITTED CHANGES  (F6 = Commit,  F7 = Rollback)";
    if (g_hMain) SetWindowTextA(g_hMain, t.c_str());
    if (g_hStatus) {                                  // status pane 1: connection
        std::string c = g_db.isConnected()
            ? (g_conn.user + "@" + (g_conn.tnsName.empty() ? g_conn.service : g_conn.tnsName))
            : std::string("Not connected");
        SendMessageA(g_hStatus, SB_SETTEXTA, 1, (LPARAM)c.c_str());
    }
}

// ---- Connections menu (multi-connection selector, Phase 2) -----------------
static void refreshTree(const std::string &filter);   // fwd (defined later)

// A short label for a connection slot: "user@tns" when connected, else its
// last-known name or a placeholder.
static std::string connSlotLabel(int i)
{
    if (i < 0 || i >= (int)g_connSlots.size()) return "";
    ConnSlot *s = g_connSlots[i];
    if (s->db->isConnected())
        return s->info.user + "@" +
               (s->info.tnsName.empty() ? s->info.service : s->info.tnsName);
    return s->name.empty() ? std::string("(not connected)") : s->name;
}

// Rebuild the top-level Connections menu: New Connection, then one checkable
// entry per open connection (the active one is checked).
static void rebuildConnMenu()
{
    if (!g_hConnMenu) return;
    while (GetMenuItemCount(g_hConnMenu) > 0) DeleteMenu(g_hConnMenu, 0, MF_BYPOSITION);
    AppendMenuA(g_hConnMenu, MF_STRING, ID_NEWCONN, "&New Connection...\tCtrl+Shift+N");
    AppendMenuA(g_hConnMenu, MF_SEPARATOR, 0, nullptr);
    for (int i = 0; i < (int)g_connSlots.size(); ++i) {
        std::string label = std::to_string(i + 1) + ".  " + connSlotLabel(i);
        UINT flags = MF_STRING | (i == g_activeSlot ? MF_CHECKED : MF_UNCHECKED);
        AppendMenuA(g_hConnMenu, flags, ID_CONN_BASE + i, label.c_str());
    }
    // Keep the optional docked panel in sync with the menu.
    if (g_hConnList) {
        SendMessageA(g_hConnList, LB_RESETCONTENT, 0, 0);
        for (int i = 0; i < (int)g_connSlots.size(); ++i) {
            std::string label = (i == g_activeSlot ? "* " : "   ") + connSlotLabel(i);
            SendMessageA(g_hConnList, LB_ADDSTRING, 0, (LPARAM)label.c_str());
        }
        SendMessageA(g_hConnList, LB_SETCURSEL, g_activeSlot, 0);
    }
}

// Find and remember the Connections popup (matched by its label, so it is
// independent of menu position), then populate it.
static void captureConnMenu(HWND hwnd)
{
    HMENU mb = GetMenu(hwnd); if (!mb) return;
    int n = GetMenuItemCount(mb);
    for (int i = 0; i < n; ++i) {
        char buf[64] = "";
        MENUITEMINFOA mi; ZeroMemory(&mi, sizeof(mi)); mi.cbSize = sizeof(mi);
        mi.fMask = MIIM_STRING | MIIM_SUBMENU; mi.dwTypeData = buf; mi.cch = sizeof(buf);
        if (GetMenuItemInfoA(mb, i, TRUE, &mi) && mi.hSubMenu) {
            std::string lbl;                       // drop the '&' mnemonic markers
            for (char *p = buf; *p; ++p) if (*p != '&') lbl += *p;
            if (lbl.find("Connections") != std::string::npos) { g_hConnMenu = mi.hSubMenu; break; }
        }
    }
    rebuildConnMenu();
}

// Make a different open connection the active one and refresh the UI for it.
static void switchConnection(int idx)
{
    if (idx < 0 || idx >= (int)g_connSlots.size() || idx == g_activeSlot) return;
    g_activeSlot = idx;
    updateTitle();                       // title/status now reflect this slot
    if (g_hFilter) SetWindowTextA(g_hFilter, "");
    if (g_db.isConnected()) refreshTree("");
    else if (g_hTree) TreeView_DeleteAllItems(g_hTree);
    rebuildConnMenu();
    setStatus(("Active connection: " + connSlotLabel(g_activeSlot)).c_str());
}
static QueryResult    g_lastResult;   // full in-memory dataset (for export/pivot/vlookup)
static int  g_ctxRow  = -1, g_ctxCol = -1;   // last right-clicked grid cell

// ---- named datasets the user captures for VLOOKUP / Pivot ----
struct NamedDataset { std::string name; QueryResult data; };
static std::vector<NamedDataset> g_datasets;   // captured result sets
static std::vector<std::string>  g_history;    // executed statements (newest last)

// ---- user preferences (Tools > Preferences), saved to settings.ini ----
struct Prefs {
    std::string dateFmt  = "YYYY-MM-DD";  // Oracle NLS_DATE_FORMAT
    int         decimals = -1;            // -1 = leave as-is; >=0 = force places
    bool        thousands = false;        // 1,234,567 grouping
    bool        plainIds  = true;         // ID/code columns shown as plain numbers (no grouping, left-aligned)
    std::string importPrefix;             // default table-name prefix for CSV/Excel import (blank = sheet/file name)
    std::string importSchema;             // default schema for imported tables (blank = your own schema)
    bool        bgImport  = false;        // allow one background import job (experimental)
    std::string workspace;                // base folder (config/ and sql/ inside)
    bool        semicolonSep = true;      // ';' separates statements
    bool        highlight    = true;      // color SQL keywords
    bool        autoUpper    = true;      // uppercase keywords as you type
    bool        captureOutput = false;    // capture DBMS_OUTPUT into a pane
    bool        floatMessages = false;    // messages pane undocked into a floating window
    bool        showGutter    = true;     // show the line-number gutter beside the editor
    bool        showWhitespace = false;   // draw dots for spaces / arrows for tabs
    bool        nullBlank     = false;     // show NULL cells as blank instead of (null)
    bool        dockConns     = false;     // keep a connections panel docked in the left pane
    std::string oracleClientPath;         // folder containing oci.dll (Instant Client)
    int         maxRows       = 200;       // default row limit for user queries (0 = all)
    bool        autoCommit   = true;      // commit DML automatically
    bool        cellEdit     = false;     // allow in-place editing of cell values (off = view-only)
    bool        rollbackOnClose = true;   // on close with pending DML, default to rollback (still asks)
    bool        autoComplete    = true;   // Ctrl+Space autocomplete popup
    bool        acTabAccept     = false;  // accept suggestion with Tab (else Enter)
    bool        expertMode      = false;  // expert mode: form-based row insert (key/sequence aware)
    int         theme        = 0;         // 0 Light 1 DarkVS 2 Charcoal 3 ModernLight
    int         winX = -1, winY = -1, winW = -1, winH = -1;  // remembered window placement (-1 = unset)
    bool        winMax = false;           // window was maximized
    int         saveTreeW = -1, saveOutputH = -1;            // remembered splitter sizes (-1 = unset)
    int         saveConnH = -1;           // remembered docked connections-panel height
    double      saveEditRatio = -1.0;     // remembered editor/grid split (-1 = unset)
    int         connColorId = 0;          // status-bar connection tint (0 = none)
    bool        wordWrap     = false;      // wrap long lines to the editor width
    bool        charCount    = false;      // show the character-count bar over the editor
    int         editFontPx   = 15;         // editor font height in px (zoom in/out)
    int         tabWidth     = 4;          // spaces per tab for the column insert/delete tool
};
static Prefs g_prefs;

static bool        looksNumeric(const std::string &);   // fwd
static std::string formatNumber(const std::string &);   // fwd
static void        layout(HWND hwnd);                    // fwd
static std::string browseForFolder(HWND owner, const char *title = "Select your Oracle wallet folder"); // fwd
static void        applySyntax(HWND edit, int dirtyLine = -1);               // fwd
static size_t      ctrlToByte(const std::string &s, size_t ctrlPos);   // fwd (CRLF/pos map)
static size_t      byteToCtrl(const std::string &s, size_t bytePos);   // fwd
static void        showComputedResult(const QueryResult &r); // fwd

// Apply the current theme to all existing controls and repaint.
static void applyTheme()
{
    g_themeIdx = (g_prefs.theme >= 0 && g_prefs.theme < kThemeCount) ? g_prefs.theme : 0;
    g_theme = kThemes[g_themeIdx];

    if (g_ctlBrush) DeleteObject(g_ctlBrush);
    if (g_winBrush) DeleteObject(g_winBrush);
    if (g_editBrush) DeleteObject(g_editBrush);
    g_ctlBrush = CreateSolidBrush(g_theme.ctlBg);
    g_winBrush = CreateSolidBrush(g_theme.winBg);
    g_editBrush = CreateSolidBrush(g_theme.editorBg);

    // Editors + result grids (per tab)
    for (auto *t : g_tabs) {
        if (t->edit) {
            SendMessageA(t->edit, EM_SETBKGNDCOLOR, 0, (LPARAM)g_theme.editorBg);
            CHARFORMAT2A cf; ZeroMemory(&cf, sizeof(cf));
            cf.cbSize = sizeof(cf); cf.dwMask = CFM_COLOR; cf.crTextColor = g_theme.editorFg;
            SendMessageA(t->edit, EM_SETCHARFORMAT, SCF_ALL, (LPARAM)&cf);
            SendMessageA(t->edit, EM_SETCHARFORMAT, SCF_DEFAULT, (LPARAM)&cf);
        }
        if (t->list) {
            ListView_SetBkColor(t->list, g_theme.gridBg);
            ListView_SetTextColor(t->list, g_theme.gridText);
            ListView_SetTextBkColor(t->list, g_theme.gridBg);
        }
    }
    if (g_hTree) {
        TreeView_SetBkColor(g_hTree, g_theme.treeBg);
        TreeView_SetTextColor(g_hTree, g_theme.text);
    }
    if (g_hOutput)
        SendMessageA(g_hOutput, EM_SETBKGNDCOLOR, 0, (LPARAM)g_theme.editorBg);

    // Dark title bar (Windows 10/11) via DWM, loaded dynamically (no extra lib).
    if (g_hMain) {
        HMODULE dwm = LoadLibraryA("dwmapi.dll");
        if (dwm) {
            typedef HRESULT (WINAPI *PSetAttr)(HWND, DWORD, LPCVOID, DWORD);
            PSetAttr f = (PSetAttr)GetProcAddress(dwm, "DwmSetWindowAttribute");
            if (f) { BOOL d = g_theme.dark ? TRUE : FALSE; f(g_hMain, 20, &d, sizeof(d)); }
            FreeLibrary(dwm);
        }
    }
    // Re-highlight editor with theme colors and repaint everything.
    if (g_hEdit) applySyntax(g_hEdit);
    if (g_hMain) { InvalidateRect(g_hMain, nullptr, TRUE);
                   RedrawWindow(g_hMain, nullptr, nullptr,
                                RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW); }
}

// Dark themes: paint the status bar ourselves (the native one stays light).
// Light/Solarized themes fall through to the OS control unchanged.
static WNDPROC g_statusOldProc = nullptr;
static LRESULT CALLBACK StatusProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (g_theme.dark || g_connColor != CLR_NONE) {
        if (m == WM_ERASEBKGND) return 1;
        if (m == WM_PAINT) {
            PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
            RECT rc; GetClientRect(h, &rc);
            HBRUSH bg = CreateSolidBrush(g_theme.ctlBg);
            FillRect(dc, &rc, bg); DeleteObject(bg);
            int parts = (int)SendMessageA(h, SB_GETPARTS, 0, 0);
            HFONT f = (HFONT)SendMessageA(h, WM_GETFONT, 0, 0);
            HFONT of = (HFONT)SelectObject(dc, f ? f : (HFONT)GetStockObject(DEFAULT_GUI_FONT));
            SetBkMode(dc, TRANSPARENT);
            HPEN pen = CreatePen(PS_SOLID, 1, g_theme.dark ? RGB(70, 70, 70) : RGB(190, 190, 190));
            HPEN op = (HPEN)SelectObject(dc, pen);
            for (int i = 0; i < parts; ++i) {
                RECT pr; SendMessageA(h, SB_GETRECT, i, (LPARAM)&pr);
                COLORREF txt = g_theme.text;
                if (i == 1 && g_connColor != CLR_NONE) {       // connection segment tint
                    HBRUSH cb = CreateSolidBrush(g_connColor);
                    FillRect(dc, &pr, cb); DeleteObject(cb);
                    int lum = (GetRValue(g_connColor) * 30 + GetGValue(g_connColor) * 59 +
                               GetBValue(g_connColor) * 11) / 100;
                    txt = (lum < 140) ? RGB(255, 255, 255) : RGB(0, 0, 0);   // contrast
                }
                char buf[512]; buf[0] = 0;
                SendMessageA(h, SB_GETTEXTA, i, (LPARAM)buf);
                SetTextColor(dc, txt);
                RECT tr = pr; tr.left += 6; tr.right -= 4;
                DrawTextA(dc, buf, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                if (i > 0) { MoveToEx(dc, pr.left, pr.top + 2, nullptr); LineTo(dc, pr.left, pr.bottom - 2); }
            }
            SelectObject(dc, op); DeleteObject(pen);
            SelectObject(dc, of);
            EndPaint(h, &ps);
            return 0;
        }
    }
    return CallWindowProcA(g_statusOldProc, h, m, w, l);
}

// ---- Dialog theming -------------------------------------------------------
// Non-default themes paint dialogs (and message boxes) to match the app, so
// popups don't stay Windows-gray on, say, Solarized Light. Done centrally with
// a CBT hook that subclasses each dialog (#32770) on first activation, rather
// than touching all ~18 dialog procedures.
static HHOOK g_dlgHook = nullptr;

static HBRUSH dlgThemeBrush(HDC dc, UINT msg)
{
    if (g_themeIdx == 0) return nullptr;          // leave the default Light theme native
    if (msg == WM_CTLCOLOREDIT || msg == WM_CTLCOLORLISTBOX) {
        SetBkColor(dc, g_theme.editorBg);
        SetTextColor(dc, g_theme.editorFg);
        return g_editBrush;
    }
    SetBkColor(dc, g_theme.ctlBg);                // DLG / STATIC / BTN
    SetTextColor(dc, g_theme.text);
    return g_ctlBrush;
}
static LRESULT CALLBACK DlgThemeSub(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR)
{
    switch (m) {
    case WM_CTLCOLORDLG:
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
        HBRUSH b = dlgThemeBrush((HDC)w, m);
        if (b) return (LRESULT)b;
        break;
    }
    case WM_NCDESTROY:
        RemoveWindowSubclass(h, DlgThemeSub, 1);
        break;
    }
    return DefSubclassProc(h, m, w, l);
}
static LRESULT CALLBACK DlgCbtProc(int code, WPARAM wp, LPARAM lp)
{
    if (code == HCBT_ACTIVATE && g_themeIdx != 0) {
        HWND h = (HWND)wp;
        char cls[40] = { 0 };
        GetClassNameA(h, cls, sizeof(cls));
        if (strcmp(cls, "#32770") == 0 && !GetPropA(h, "DPThemed")) {
            SetPropA(h, "DPThemed", (HANDLE)1);
            SetWindowSubclass(h, DlgThemeSub, 1, 0);
            // Visual-styled check boxes / radio buttons draw their own label text in
            // the system colour and ignore WM_CTLCOLORBTN, so on a dark dialog the
            // label is near-black and unreadable. Drop visual styles on them so the
            // classic control honours our themed (light) text colour.
            if (g_theme.dark) {
                EnumChildWindows(h, +[](HWND c, LPARAM) -> BOOL {
                    char cc[16] = { 0 };
                    GetClassNameA(c, cc, sizeof(cc));
                    if (lstrcmpiA(cc, "Button") == 0) {
                        LONG bt = GetWindowLongA(c, GWL_STYLE) & BS_TYPEMASK;
                        if (bt == BS_CHECKBOX || bt == BS_AUTOCHECKBOX ||
                            bt == BS_RADIOBUTTON || bt == BS_AUTORADIOBUTTON ||
                            bt == BS_3STATE || bt == BS_AUTO3STATE)
                            SetWindowTheme(c, L"", L"");
                    }
                    return TRUE;
                }, 0);
            }
            RedrawWindow(h, nullptr, nullptr,
                         RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_ERASE | RDW_UPDATENOW);
        }
    }
    return CallNextHookEx(g_dlgHook, code, wp, lp);
}

// ---- header subclass (lets a column header start an OLE drag) ----
static WNDPROC  g_hdrOldProc  = nullptr;   // original header window proc
static void     sortGridByColumn(int dataCol);   // fwd (defined near WndProc)

// ---- column / block editing in the SQL editor (Alt + drag) ----
static WNDPROC  g_editOldProc   = nullptr; // original RichEdit window proc
static HWND     g_hAcList     = nullptr;   // auto-complete popup listbox
static WNDPROC  g_acOldProc   = nullptr;   // its original proc
static HWND     g_acEdit      = nullptr;   // editor the popup serves
static int      g_acWordStart = 0;         // char index where the typed word began

static LRESULT CALLBACK HeaderProc(HWND, UINT, WPARAM, LPARAM);  // forward decl
static void sortGridByColumn(int dataCol);                       // forward decl
static void moveColumnTo(int srcLvCol, int dstLvCol);            // forward decl
// Runtime command ids for the results-grid column menu (header + cell right-click).
enum { ID_COL_LEFT = 40036, ID_COL_RIGHT = 40037, ID_COL_SORTA = 40038, ID_COL_SORTD = 40039, ID_COL_STATS = 40040 };

// Right-click menu for the Messages pane (g_hOutput). The pane is shared by every
// query tab, so Clear empties it no matter which tab is active.
enum { ID_MSG_COPY = 40041, ID_MSG_SELALL = 40042, ID_MSG_CLEAR = 40043 };
static WNDPROC g_outOldProc = nullptr;
static LRESULT CALLBACK OutputProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_CONTEXTMENU) {
        POINT pt = { (short)LOWORD(l), (short)HIWORD(l) };
        if (pt.x == -1 && pt.y == -1) { RECT rc; GetWindowRect(h, &rc); pt.x = rc.left + 12; pt.y = rc.top + 12; }
        DWORD sel = (DWORD)SendMessageA(h, EM_GETSEL, 0, 0);
        bool  hasSel = LOWORD(sel) != HIWORD(sel);
        int   len    = GetWindowTextLengthA(h);
        HMENU mn = CreatePopupMenu();
        AppendMenuA(mn, MF_STRING | (hasSel ? 0u : MF_GRAYED), ID_MSG_COPY,   "Copy");
        AppendMenuA(mn, MF_STRING | (len    ? 0u : MF_GRAYED), ID_MSG_SELALL, "Select All");
        AppendMenuA(mn, MF_SEPARATOR, 0, "");
        AppendMenuA(mn, MF_STRING | (len    ? 0u : MF_GRAYED), ID_MSG_CLEAR,  "Clear");
        int cmd = (int)TrackPopupMenu(mn, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, h, NULL);
        DestroyMenu(mn);
        if      (cmd == ID_MSG_COPY)   SendMessageA(h, WM_COPY, 0, 0);
        else if (cmd == ID_MSG_SELALL) SendMessageA(h, EM_SETSEL, 0, -1);
        else if (cmd == ID_MSG_CLEAR)  SetWindowTextA(h, "");
        return 0;
    }
    return CallWindowProcA(g_outOldProc, h, m, w, l);
}
static LRESULT CALLBACK EditProc(HWND, UINT, WPARAM, LPARAM);    // forward decl
static void showAutoComplete(HWND edit);                          // forward decl
static void acAccept();
static void acCancel();

// ---- OLE drag-and-drop (implemented in DragDrop.cpp) ----
extern "C" void StartTextDrag(const std::string &text);
extern "C" bool RegisterEditorDropTarget(HWND hEdit);

// Use neutral connection defaults; users configure their own database.
static void initConnectionDefaults()
{
    g_conn.walletDir.clear();
    g_conn.service = "ORCLPDB1";
    g_conn.tnsName.clear();
    g_conn.user.clear();
}

// Browser categories: {display label, Db type code}
static const char *kCategories[][2] = {
    {"Tables",     "TABLE"},
    {"Views",      "VIEW"},
    {"Procedures", "PROCEDURE"},
    {"Functions",  "FUNCTION"},
    {"Packages",   "PACKAGE"},
    {"Sequences",  "SEQUENCE"},
    {"Triggers",   "TRIGGER"},
};

static std::string g_statusBase;   // last message shown in status pane 0 (restored after a selection aggregate)

static void setStatus(const char *text)
{
    g_statusBase = text ? text : "";
    SendMessageA(g_hStatus, SB_SETTEXTA, 0, (LPARAM)text);
}

// Update the right status pane with the caret's line/column.
static void updateCaretStatus()
{
    if (!g_hEdit || !g_hStatus) return;
    DWORD a = 0, b = 0;
    SendMessageA(g_hEdit, EM_GETSEL, (WPARAM)&a, (LPARAM)&b);
    int line  = (int)SendMessageA(g_hEdit, EM_EXLINEFROMCHAR, 0, (LPARAM)a);
    int start = (int)SendMessageA(g_hEdit, EM_LINEINDEX, line, 0);
    char buf[64];
    wsprintfA(buf, "Ln %d, Col %d", line + 1, (int)a - start + 1);
    SendMessageA(g_hStatus, SB_SETTEXTA, 3, (LPARAM)buf);
}

// Create one tab's editor + results grid (parented to the main window).
static Tab *createTabControls(HWND hwnd)
{
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE);
    Tab *t = new Tab();

    t->edit = CreateWindowExA(WS_EX_CLIENTEDGE, "RichEdit20A", "",
        WS_CHILD | WS_VSCROLL | WS_HSCROLL | WS_CLIPSIBLINGS |
        ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | ES_NOHIDESEL,
        0, 0, 0, 0, hwnd, nullptr, hInst, nullptr);
    SendMessageA(t->edit, EM_EXLIMITTEXT, 0, 1 << 20);
    SendMessageA(t->edit, EM_SETTARGETDEVICE, 0, g_prefs.wordWrap ? 0 : 1);   // wrap vs horiz-scroll
    SendMessageA(t->edit, WM_SETFONT, (WPARAM)g_hMono, TRUE);
    SendMessageA(t->edit, EM_SETEVENTMASK, 0, ENM_CHANGE | ENM_SELCHANGE);

    t->list = CreateWindowExA(0, WC_LISTVIEWA, "",
        WS_CHILD | WS_BORDER | LVS_REPORT | LVS_SHOWSELALWAYS,
        0, 0, 0, 0, hwnd, nullptr, hInst, nullptr);
    ListView_SetExtendedListViewStyle(t->list,
        LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER | LVS_EX_HEADERDRAGDROP);
    SetWindowTheme(t->list, L"Explorer", nullptr);   // modern selection/hover
    if (g_hUI) SendMessageA(t->list, WM_SETFONT, (WPARAM)g_hUI, TRUE);

    HWND hHdr = ListView_GetHeader(t->list);
    if (hHdr)
        t->hdrOld = (WNDPROC)SetWindowLongPtrA(hHdr, GWLP_WNDPROC, (LONG_PTR)HeaderProc);
    t->editOld = (WNDPROC)SetWindowLongPtrA(t->edit, GWLP_WNDPROC, (LONG_PTR)EditProc);
    RegisterEditorDropTarget(t->edit);
    return t;
}

// Point the active-control globals at tab i, show it, hide the others.
static void switchTab(int i)
{
    if (i < 0 || i >= (int)g_tabs.size()) return;
    g_activeTab = i;
    for (int k = 0; k < (int)g_tabs.size(); ++k) {
        int sw = (k == i) ? SW_SHOW : SW_HIDE;
        ShowWindow(g_tabs[k]->edit, sw);
        ShowWindow(g_tabs[k]->list, sw);
    }
    Tab *t = g_tabs[i];
    g_hEdit       = t->edit;          // existing code uses these "active" globals
    g_hList       = t->list;
    g_editOldProc = t->editOld;
    g_hdrOldProc  = t->hdrOld;
    g_lastResult  = t->lastResult;    // export/prefs use the active tab's data
    TabCtrl_SetCurSel(g_hTabs, i);
    layout(g_hMain);
    if (g_prefs.highlight) applySyntax(t->edit);
    if (g_prefs.charCount) updateCharCount();
    SetFocus(t->edit);
}

// Add a new tab (inserted before the trailing "+" item) and switch to it.
static void addTab()
{
    Tab *t = createTabControls(g_hMain);
    g_tabs.push_back(t);
    int idx = (int)g_tabs.size() - 1;
    char label[32]; wsprintfA(label, "Query %d", idx + 1);
    t->title = label;
    TCITEMA ti; ZeroMemory(&ti, sizeof(ti));
    ti.mask = TCIF_TEXT; ti.pszText = label;
    TabCtrl_InsertItem(g_hTabs, idx, &ti);   // before the "+" at the end
    // Theme the freshly created controls so a new tab matches the active theme
    // immediately (otherwise the new editor flashes the default light colours).
    if (t->edit) {
        SendMessageA(t->edit, EM_SETBKGNDCOLOR, 0, (LPARAM)g_theme.editorBg);
        CHARFORMAT2A cf; ZeroMemory(&cf, sizeof(cf));
        cf.cbSize = sizeof(cf); cf.dwMask = CFM_COLOR; cf.crTextColor = g_theme.editorFg;
        SendMessageA(t->edit, EM_SETCHARFORMAT, SCF_ALL, (LPARAM)&cf);
        SendMessageA(t->edit, EM_SETCHARFORMAT, SCF_DEFAULT, (LPARAM)&cf);
    }
    if (t->list) {
        ListView_SetBkColor(t->list, g_theme.gridBg);
        ListView_SetTextColor(t->list, g_theme.gridText);
        ListView_SetTextBkColor(t->list, g_theme.gridBg);
    }
    switchTab(idx);
}

// Close the active tab (always keep at least one).
static void closeActiveTab()
{
    if (g_tabs.size() <= 1) return;
    int i = g_activeTab;
    Tab *t = g_tabs[i];
    DestroyWindow(t->edit);
    DestroyWindow(t->list);
    delete t;
    g_tabs.erase(g_tabs.begin() + i);
    TabCtrl_DeleteItem(g_hTabs, i);
    switchTab(i < (int)g_tabs.size() ? i : (int)g_tabs.size() - 1);
}

// Close a specific tab by index (used by the tab's X button).
static void closeTabIndex(int i)
{
    if (i < 0 || i >= (int)g_tabs.size() || g_tabs.size() <= 1) return;
    Tab *t = g_tabs[i];
    DestroyWindow(t->edit);
    DestroyWindow(t->list);
    delete t;
    g_tabs.erase(g_tabs.begin() + i);
    TabCtrl_DeleteItem(g_hTabs, i);
    int sel = (i < (int)g_tabs.size()) ? i : (int)g_tabs.size() - 1;
    switchTab(sel);
}

static std::string editorText();        // fwd
static bool g_suppressChange = false;   // ignore EN_CHANGE during programmatic loads
static bool g_hlFull        = false;    // next debounced highlight: true = full/window, false = edited line only
static int  g_prevLineCount = -1;       // line count at last highlight (detects paste / multi-line edits)
static bool g_ociReady = false;         // true once oci.dll is loaded (Instant Client)

static std::string baseName(const std::string &path)
{
    size_t s = path.find_last_of("\\/");
    return (s == std::string::npos) ? path : path.substr(s + 1);
}

// Update a tab's visible label: "* name" when dirty.
static void updateTabLabel(int i)
{
    if (i < 0 || i >= (int)g_tabs.size()) return;
    Tab *t = g_tabs[i];
    std::string lbl = (t->dirty ? "*" : "") + t->title;
    char buf[128];
    lstrcpynA(buf, lbl.c_str(), sizeof(buf));
    TCITEMA ti; ZeroMemory(&ti, sizeof(ti));
    ti.mask = TCIF_TEXT; ti.pszText = buf;
    TabCtrl_SetItem(g_hTabs, i, &ti);
}

// Reorder: move the tab at `from` to position `to`, keeping it selected.
static void moveTab(int from, int to)
{
    int n = (int)g_tabs.size();
    if (from < 0 || from >= n || to < 0 || to >= n || from == to) return;
    Tab *t = g_tabs[from];
    g_tabs.erase(g_tabs.begin() + from);
    g_tabs.insert(g_tabs.begin() + to, t);
    for (int i = 0; i < n; ++i) updateTabLabel(i);   // re-label items to the new order
    switchTab(to);                                   // the moved tab stays active
}

static void markDirty()
{
    if (g_activeTab < 0 || g_activeTab >= (int)g_tabs.size()) return;
    Tab *t = g_tabs[g_activeTab];
    if (!t->dirty) { t->dirty = true; updateTabLabel(g_activeTab); }
}

// Default directory for SQL files (workspace/sql if set).
static std::string sqlDir()
{
    if (!g_prefs.workspace.empty()) {
        std::string d = g_prefs.workspace + "\\sql";
        CreateDirectoryA(g_prefs.workspace.c_str(), nullptr);
        CreateDirectoryA(d.c_str(), nullptr);
        return d;
    }
    return "";
}

static void doOpenFile(HWND hwnd)
{
    char path[MAX_PATH] = "";
    std::string initDir = sqlDir();
    OPENFILENAMEA ofn; ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = hwnd;
    ofn.lpstrFilter = "SQL files\0*.sql\0All files\0*.*\0";
    ofn.lpstrFile   = path;
    ofn.nMaxFile    = MAX_PATH;
    ofn.lpstrDefExt = "sql";
    if (!initDir.empty()) ofn.lpstrInitialDir = initDir.c_str();
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameA(&ofn)) return;

    FILE *f = fopen(path, "rb");
    if (!f) { setStatus("Could not open file."); return; }
    std::string text;
    char buf[4096]; size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
    fclose(f);

    addTab();                                  // open into a fresh tab
    Tab *t = g_tabs[g_activeTab];
    g_suppressChange = true;
    SetWindowTextA(t->edit, text.c_str());
    g_suppressChange = false;
    t->filePath = path;
    t->title    = baseName(path);
    t->dirty    = false;
    updateTabLabel(g_activeTab);
    if (g_prefs.highlight) applySyntax(t->edit);
    pushRecent(path);
    setStatus(("Opened " + std::string(path)).c_str());
}

static bool writeTabToFile(Tab *, const std::string &path)
{
    std::string text = editorText();           // active editor
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) { setStatus("Could not save file."); return false; }
    fwrite(text.data(), 1, text.size(), f);
    fclose(f);
    return true;
}

static void doSaveAs(HWND hwnd)
{
    if (g_activeTab < 0) return;
    Tab *t = g_tabs[g_activeTab];
    char path[MAX_PATH];
    lstrcpynA(path, t->filePath.empty() ? "query.sql" : t->filePath.c_str(), MAX_PATH);
    std::string initDir = sqlDir();
    OPENFILENAMEA ofn; ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = hwnd;
    ofn.lpstrFilter = "SQL files\0*.sql\0All files\0*.*\0";
    ofn.lpstrFile   = path;
    ofn.nMaxFile    = MAX_PATH;
    ofn.lpstrDefExt = "sql";
    if (!initDir.empty()) ofn.lpstrInitialDir = initDir.c_str();
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!GetSaveFileNameA(&ofn)) return;

    if (writeTabToFile(t, path)) {
        t->filePath = path;
        t->title    = baseName(path);
        t->dirty    = false;
        updateTabLabel(g_activeTab);
        pushRecent(path);
        setStatus(("Saved " + std::string(path)).c_str());
    }
}

// ---- Recent Files (MRU) ----------------------------------------------------
// The "Recent Files" submenu is populated at runtime from g_recent.
static void rebuildRecentMenu()
{
    if (!g_hRecentMenu) return;
    while (GetMenuItemCount(g_hRecentMenu) > 0) DeleteMenu(g_hRecentMenu, 0, MF_BYPOSITION);
    if (g_recent.empty()) {
        AppendMenuA(g_hRecentMenu, MF_STRING | MF_GRAYED, ID_RECENT_NONE, "(none)");
        return;
    }
    for (size_t i = 0; i < g_recent.size(); ++i) {
        std::string label = std::to_string(i + 1) + "  " + g_recent[i];
        AppendMenuA(g_hRecentMenu, MF_STRING, ID_RECENT_BASE + (int)i, label.c_str());
    }
}

static void pushRecent(const std::string &path)
{
    if (path.empty()) return;
    for (size_t i = 0; i < g_recent.size(); ++i)
        if (_stricmp(g_recent[i].c_str(), path.c_str()) == 0) { g_recent.erase(g_recent.begin() + i); break; }
    g_recent.insert(g_recent.begin(), path);
    if ((int)g_recent.size() > kMaxRecent) g_recent.resize(kMaxRecent);
    rebuildRecentMenu();                          // persisted to settings.ini on exit
}

// Find the (only) nested popup in the File menu and remember it as the MRU list.
static void captureRecentMenu(HWND hwnd)
{
    HMENU mb = GetMenu(hwnd); if (!mb) return;
    HMENU file = GetSubMenu(mb, 0); if (!file) return;
    int n = GetMenuItemCount(file);
    for (int i = 0; i < n; ++i) {
        HMENU sm = GetSubMenu(file, i);
        if (sm) { g_hRecentMenu = sm; break; }
    }
    rebuildRecentMenu();
}

static void openRecent(int idx, HWND hwnd)
{
    if (idx < 0 || idx >= (int)g_recent.size()) return;
    std::string path = g_recent[idx];
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) {                                      // file gone - drop it from the list
        setStatus(("File no longer found: " + path).c_str());
        g_recent.erase(g_recent.begin() + idx);
        rebuildRecentMenu();
        return;
    }
    std::string text; char buf[4096]; size_t nr;
    while ((nr = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, nr);
    fclose(f);

    addTab();
    Tab *t = g_tabs[g_activeTab];
    g_suppressChange = true;
    SetWindowTextA(t->edit, text.c_str());
    g_suppressChange = false;
    t->filePath = path;
    t->title    = baseName(path);
    t->dirty    = false;
    updateTabLabel(g_activeTab);
    if (g_prefs.highlight) applySyntax(t->edit);
    pushRecent(path);
    setStatus(("Opened " + path).c_str());
}

// ---- Snippets library (workspace\snippets\*.sql) --------------------------
static std::string snippetsDir()
{
    if (g_prefs.workspace.empty()) return "";
    std::string d = g_prefs.workspace + "\\snippets";
    CreateDirectoryA(g_prefs.workspace.c_str(), nullptr);
    CreateDirectoryA(d.c_str(), nullptr);
    return d;
}

// Scan the snippets folder and (re)build the Snippets submenu.
// Built-in DBA snippets, always available at the top of the Snippets submenu.
struct BuiltinSnip { const char *name; const char *sql; };
static const BuiltinSnip kBuiltinSnips[] = {
    { "Active sessions",
      "SELECT sid, serial#, username, status, sql_id, machine, program, logon_time\n"
      "  FROM v$session\n WHERE type = 'USER'\n ORDER BY status, username;" },
    { "My session",
      "SELECT sid, serial#, username, sql_id, program\n"
      "  FROM v$session\n WHERE sid = SYS_CONTEXT('USERENV','SID');" },
    { "Blocking locks",
      "SELECT blocking_session, sid, serial#, username, sql_id, event\n"
      "  FROM v$session\n WHERE blocking_session IS NOT NULL\n ORDER BY blocking_session;" },
};
static const int kBuiltinSnipCount = (int)(sizeof(kBuiltinSnips) / sizeof(kBuiltinSnips[0]));

static void rebuildSnippetMenu()
{
    if (!g_hSnippetMenu) return;
    while (GetMenuItemCount(g_hSnippetMenu) > 0) DeleteMenu(g_hSnippetMenu, 0, MF_BYPOSITION);

    // Built-in snippets first, then a separator, then the user's saved ones.
    for (int i = 0; i < kBuiltinSnipCount; ++i)
        AppendMenuA(g_hSnippetMenu, MF_STRING, ID_BSNIP_BASE + i, kBuiltinSnips[i].name);
    AppendMenuA(g_hSnippetMenu, MF_SEPARATOR, 0, nullptr);

    g_snippets.clear();
    std::string dir = snippetsDir();
    if (!dir.empty()) {
        WIN32_FIND_DATAA fd; std::string pat = dir + "\\*.sql";
        HANDLE h = FindFirstFileA(pat.c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                if ((int)g_snippets.size() >= kMaxSnip) break;
                g_snippets.push_back(dir + "\\" + fd.cFileName);
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
    }
    if (g_snippets.empty()) {
        AppendMenuA(g_hSnippetMenu, MF_STRING | MF_GRAYED, ID_SNIP_NONE, "(your saved snippets appear here)");
        return;
    }
    for (size_t i = 0; i < g_snippets.size(); ++i) {
        std::string name = baseName(g_snippets[i]);
        size_t dot = name.rfind('.'); if (dot != std::string::npos) name = name.substr(0, dot);
        AppendMenuA(g_hSnippetMenu, MF_STRING, ID_SNIP_BASE + (int)i, name.c_str());
    }
}

// Find the Snippets submenu (the first nested popup of the Query menu).
static void captureSnippetMenu(HWND hwnd)
{
    HMENU mb = GetMenu(hwnd); if (!mb) return;
    HMENU q = GetSubMenu(mb, 1);  if (!q)  return;   // 0=File, 1=Query
    int n = GetMenuItemCount(q);
    for (int i = 0; i < n; ++i) {
        HMENU sm = GetSubMenu(q, i);
        if (sm) { g_hSnippetMenu = sm; break; }
    }
    rebuildSnippetMenu();
}

static void insertSnippet(int idx)
{
    if (idx < 0 || idx >= (int)g_snippets.size() || !g_hEdit) return;
    FILE *f = fopen(g_snippets[idx].c_str(), "rb");
    if (!f) { setStatus("Snippet not found."); rebuildSnippetMenu(); return; }
    std::string text; char buf[4096]; size_t nr;
    while ((nr = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, nr);
    fclose(f);
    SendMessageA(g_hEdit, EM_REPLACESEL, TRUE, (LPARAM)text.c_str());   // insert at caret
    if (g_prefs.highlight) applySyntax(g_hEdit);
    if (g_activeTab >= 0) { g_tabs[g_activeTab]->dirty = true; updateTabLabel(g_activeTab); }
    setStatus(("Inserted snippet: " + baseName(g_snippets[idx])).c_str());
}

static void insertBuiltinSnippet(int idx)
{
    if (idx < 0 || idx >= kBuiltinSnipCount || !g_hEdit) return;
    SendMessageA(g_hEdit, EM_REPLACESEL, TRUE, (LPARAM)kBuiltinSnips[idx].sql);
    if (g_prefs.highlight) applySyntax(g_hEdit);
    if (g_activeTab >= 0) { g_tabs[g_activeTab]->dirty = true; updateTabLabel(g_activeTab); }
    setStatus((std::string("Inserted snippet: ") + kBuiltinSnips[idx].name).c_str());
}

static void saveSnippet(HWND hwnd)
{
    if (g_prefs.workspace.empty()) {
        MessageBoxA(hwnd, "Set a Workspace folder in Tools > Preferences first - "
                          "snippets are stored there.", "Snippets", MB_ICONINFORMATION);
        return;
    }
    if (!g_hEdit) return;
    DWORD a = 0, b = 0; SendMessageA(g_hEdit, EM_GETSEL, (WPARAM)&a, (LPARAM)&b);
    std::string text = editorText();
    if (b > a) text = text.substr(ctrlToByte(text, a), ctrlToByte(text, b) - ctrlToByte(text, a));   // save selection if any
    if (text.find_first_not_of(" \t\r\n") == std::string::npos) {
        setStatus("Nothing to save as a snippet.");
        return;
    }
    std::string name;
    if (!promptText(hwnd, "Snippet name:", "", name)) return;
    name = trimStr(name);
    if (name.empty()) return;
    std::string safe;                                  // sanitize to a filename
    for (char c : name) safe += (isalnum((unsigned char)c) || c == '_' || c == '-' || c == ' ') ? c : '_';
    std::string path = snippetsDir() + "\\" + safe + ".sql";
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) { MessageBoxA(hwnd, "Could not write the snippet file.", "Snippets", MB_ICONERROR); return; }
    fwrite(text.data(), 1, text.size(), f);
    fclose(f);
    rebuildSnippetMenu();
    setStatus(("Saved snippet: " + safe).c_str());
}

static void doSaveTab(HWND hwnd)
{
    if (g_activeTab < 0) return;
    Tab *t = g_tabs[g_activeTab];
    if (t->filePath.empty()) { doSaveAs(hwnd); return; }
    if (writeTabToFile(t, t->filePath)) {
        t->dirty = false;
        updateTabLabel(g_activeTab);
        setStatus(("Saved " + t->filePath).c_str());
    }
}

// On exit: offer to save each unsaved query tab, one by one. Returns false if
// the user cancels (so the close is aborted).
static bool confirmSaveAllTabs(HWND hwnd)
{
    for (int i = 0; i < (int)g_tabs.size(); ++i) {
        if (!g_tabs[i]->dirty) continue;
        switchTab(i);                                   // show what's being saved
        std::string msg = "Save changes to \"" + g_tabs[i]->title + "\"?";
        int r = MessageBoxA(hwnd, msg.c_str(), "DPSQLStudio",
                            MB_YESNOCANCEL | MB_ICONQUESTION);
        if (r == IDCANCEL) return false;                // abort exit
        if (r == IDYES) {
            doSaveTab(hwnd);
            if (g_tabs[i]->dirty) return false;         // Save As cancelled -> abort
        }
        // IDNO: discard this tab's changes
    }
    return true;
}

// Subclass of the tab control: detect clicks on a tab's X (close) glyph.
static LRESULT CALLBACK TabBarProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_ERASEBKGND) {                 // theme the strip behind/around the tabs
        HDC dc = (HDC)w;
        RECT rc; GetClientRect(h, &rc);
        HBRUSH b = CreateSolidBrush(g_theme.winBg);
        FillRect(dc, &rc, b); DeleteObject(b);
        return 1;
    }
    if (m == WM_LBUTTONDOWN) {
        POINT p = { (short)LOWORD(l), (short)HIWORD(l) };
        TCHITTESTINFO ht; ZeroMemory(&ht, sizeof(ht)); ht.pt = p;
        int idx = TabCtrl_HitTest(h, &ht);
        if (idx >= 0 && idx < (int)g_tabs.size()) {       // a real tab (not "+")
            RECT rc; TabCtrl_GetItemRect(h, idx, &rc);
            if (p.x >= rc.right - 18 && p.x <= rc.right - 4) {
                closeTabIndex(idx);
                return 0;                                 // consume the click
            }
            g_tabDragIdx = idx; g_tabDragging = false; g_tabDragX = p.x;  // arm a drag
        } else {
            g_tabDragIdx = -1;
        }
        // fall through: let the control select the clicked tab
    }
    else if (m == WM_MOUSEMOVE && (w & MK_LBUTTON) && g_tabDragIdx >= 0) {
        POINT p = { (short)LOWORD(l), (short)HIWORD(l) };
        if (!g_tabDragging && abs(p.x - g_tabDragX) > 8) { g_tabDragging = true; SetCapture(h); }
        if (g_tabDragging) {
            TCHITTESTINFO ht; ZeroMemory(&ht, sizeof(ht)); ht.pt = p;
            int over = TabCtrl_HitTest(h, &ht);
            if (over >= 0 && over < (int)g_tabs.size() && over != g_tabDragIdx) {
                moveTab(g_tabDragIdx, over);
                g_tabDragIdx = over;                      // dragged tab now lives here
            }
            return 0;
        }
    }
    else if (m == WM_LBUTTONUP) {
        bool wasDragging = g_tabDragging;
        if (g_tabDragging) ReleaseCapture();
        g_tabDragging = false; g_tabDragIdx = -1;
        if (wasDragging) return 0;                        // already handled by the drag
    }
    else if (m == WM_CAPTURECHANGED) {
        g_tabDragging = false; g_tabDragIdx = -1;
    }
    return CallWindowProcA(g_tabsOldProc, h, m, w, l);
}

// Draw a single 24x24 flat glyph onto a bitmap (magenta = transparent).
static HBITMAP makeGlyph(int which)
{
    const int S = 24;
    HDC dc = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, S, S);
    HBITMAP old = (HBITMAP)SelectObject(mem, bmp);

    HBRUSH bg = CreateSolidBrush(RGB(255, 0, 255));   // transparent key
    RECT rc = { 0, 0, S, S };
    FillRect(mem, &rc, bg);
    DeleteObject(bg);
    SetBkMode(mem, TRANSPARENT);

    auto fill = [&](COLORREF c) { return CreateSolidBrush(c); };
    auto pen  = [&](COLORREF c, int w) { return CreatePen(PS_SOLID, w, c); };

    COLORREF blue = RGB(30, 110, 200), green = RGB(40, 160, 70),
             amber = RGB(220, 160, 40), red = RGB(200, 60, 60),
             gray = RGB(90, 100, 115);

    switch (which) {
    case 0: { // New tab: green plus
        HBRUSH b = fill(green); HBRUSH o = (HBRUSH)SelectObject(mem, b);
        RECT v = { 10, 4, 14, 20 }; FillRect(mem, &v, b);
        RECT h = { 4, 10, 20, 14 }; FillRect(mem, &h, b);
        SelectObject(mem, o); DeleteObject(b); break; }
    case 1: { // Open: amber folder
        HBRUSH b = fill(amber); HBRUSH o = (HBRUSH)SelectObject(mem, b);
        RECT tab = { 4, 6, 11, 10 }; FillRect(mem, &tab, b);
        RECT body = { 4, 9, 20, 19 }; FillRect(mem, &body, b);
        SelectObject(mem, o); DeleteObject(b); break; }
    case 2: { // Save: blue floppy
        HBRUSH b = fill(blue); HBRUSH o = (HBRUSH)SelectObject(mem, b);
        RECT body = { 4, 4, 20, 20 }; FillRect(mem, &body, b);
        HBRUSH w = fill(RGB(255,255,255)); SelectObject(mem, w);
        RECT lbl = { 8, 12, 16, 19 }; FillRect(mem, &lbl, w);
        RECT sl  = { 13, 5, 17, 9 };  FillRect(mem, &sl, w);
        SelectObject(mem, o); DeleteObject(b); DeleteObject(w); break; }
    case 3: { // Run: green play triangle
        HBRUSH b = fill(green); HBRUSH o = (HBRUSH)SelectObject(mem, b);
        POINT t[3] = { {7,4}, {7,20}, {20,12} };
        HPEN p = pen(green,1); HPEN op = (HPEN)SelectObject(mem, p);
        Polygon(mem, t, 3);
        SelectObject(mem, o); SelectObject(mem, op);
        DeleteObject(b); DeleteObject(p); break; }
    case 4: { // Script: two triangles
        HBRUSH b = fill(blue); HBRUSH o = (HBRUSH)SelectObject(mem, b);
        HPEN p = pen(blue,1); HPEN op = (HPEN)SelectObject(mem, p);
        POINT t1[3] = { {5,5}, {5,19}, {13,12} }; Polygon(mem, t1, 3);
        POINT t2[3] = { {12,5}, {12,19}, {20,12} }; Polygon(mem, t2, 3);
        SelectObject(mem, o); SelectObject(mem, op);
        DeleteObject(b); DeleteObject(p); break; }
    case 5: { // Commit: green check
        HPEN p = pen(green, 3); HPEN op = (HPEN)SelectObject(mem, p);
        MoveToEx(mem, 5, 12, nullptr); LineTo(mem, 10, 18); LineTo(mem, 20, 5);
        SelectObject(mem, op); DeleteObject(p); break; }
    case 6: { // Rollback: red back arrow
        HPEN p = pen(red, 3); HPEN op = (HPEN)SelectObject(mem, p);
        MoveToEx(mem, 18, 7, nullptr); LineTo(mem, 8, 7);
        MoveToEx(mem, 8, 7, nullptr);  LineTo(mem, 12, 3);
        MoveToEx(mem, 8, 7, nullptr);  LineTo(mem, 12, 11);
        MoveToEx(mem, 8, 7, nullptr);  LineTo(mem, 16, 7);
        MoveToEx(mem, 16, 7, nullptr); LineTo(mem, 18, 18);
        SelectObject(mem, op); DeleteObject(p); break; }
    case 7: { // VLOOKUP: gray two-box + arrow
        HPEN p = pen(gray, 2); HPEN op = (HPEN)SelectObject(mem, p);
        HBRUSH hb = (HBRUSH)GetStockObject(NULL_BRUSH);
        HBRUSH ob = (HBRUSH)SelectObject(mem, hb);
        Rectangle(mem, 3, 6, 10, 18);
        Rectangle(mem, 14, 6, 21, 18);
        MoveToEx(mem, 10, 12, nullptr); LineTo(mem, 14, 12);
        SelectObject(mem, op); SelectObject(mem, ob); DeleteObject(p); break; }
    case 8: { // Pivot: blue 2x2 grid
        HBRUSH b = fill(blue); HBRUSH o = (HBRUSH)SelectObject(mem, b);
        RECT a = {4,4,11,11}, c = {13,4,20,11}, d = {4,13,11,20}, e = {13,13,20,20};
        FillRect(mem,&a,b); FillRect(mem,&c,b); FillRect(mem,&d,b); FillRect(mem,&e,b);
        SelectObject(mem, o); DeleteObject(b); break; }
    case 9: { // Refresh: green circular arrow
        HPEN p = pen(green, 2); HPEN op = (HPEN)SelectObject(mem, p);
        HBRUSH hb = (HBRUSH)GetStockObject(NULL_BRUSH);
        HBRUSH ob = (HBRUSH)SelectObject(mem, hb);
        Arc(mem, 5, 5, 19, 19, 17, 6, 7, 5);          // ~3/4 circle
        MoveToEx(mem, 17, 5, nullptr); LineTo(mem, 19, 9);  // arrowhead
        MoveToEx(mem, 17, 5, nullptr); LineTo(mem, 13, 7);
        SelectObject(mem, op); SelectObject(mem, ob); DeleteObject(p); break; }
    }

    SelectObject(mem, old);
    DeleteDC(mem);
    ReleaseDC(nullptr, dc);
    return bmp;
}

static WNDPROC g_toolOldProc = nullptr;
// Paint the toolbar strip from the app theme (otherwise it shows the system
// button-face colour, which doesn't match the rest of the themed UI).
static LRESULT CALLBACK ToolbarProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_ERASEBKGND) {
        RECT rc; GetClientRect(h, &rc);
        HBRUSH b = CreateSolidBrush(g_theme.winBg);
        FillRect((HDC)w, &rc, b);
        DeleteObject(b);
        return 1;
    }
    return CallWindowProcA(g_toolOldProc, h, m, w, l);
}

static void createToolbar(HWND hwnd)
{
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE);
    g_hToolbar = CreateWindowExA(0, TOOLBARCLASSNAMEA, "",
        WS_CHILD | WS_VISIBLE | TBSTYLE_FLAT | TBSTYLE_TOOLTIPS | CCS_NODIVIDER | CCS_NORESIZE,
        0, 0, 0, 0, hwnd, nullptr, hInst, nullptr);
    SetWindowTheme(g_hToolbar, L"", L"");   // drop system backdrop; we paint it ourselves
    g_toolOldProc = (WNDPROC)SetWindowLongPtrA(g_hToolbar, GWLP_WNDPROC, (LONG_PTR)ToolbarProc);
    SendMessageA(g_hToolbar, TB_BUTTONSTRUCTSIZE, sizeof(TBBUTTON), 0);

    HIMAGELIST il = ImageList_Create(24, 24, ILC_COLOR24 | ILC_MASK, 10, 0);
    for (int i = 0; i < 10; ++i) {
        HBITMAP bmp = makeGlyph(i);
        ImageList_AddMasked(il, bmp, RGB(255, 0, 255));
        DeleteObject(bmp);
    }
    SendMessageA(g_hToolbar, TB_SETIMAGELIST, 0, (LPARAM)il);
    SendMessageA(g_hToolbar, TB_SETBUTTONSIZE, 0, MAKELONG(30, 30));

    struct { int img, cmd; } defs[] = {
        {0, ID_NEWTAB}, {1, ID_OPENFILE}, {2, ID_SAVEFILE},
        {-1, 0},        // separator
        {9, ID_REFRESH},
        {-1, 0},
        {3, ID_EXECUTE}, {4, ID_RUNTAB},
        {-1, 0},
        {5, ID_COMMIT}, {6, ID_ROLLBACK},
        {-1, 0},
        {7, ID_VLOOKUP}, {8, ID_PIVOT},
    };
    for (auto &d : defs) {
        TBBUTTON b; ZeroMemory(&b, sizeof(b));
        if (d.img < 0) { b.fsStyle = TBSTYLE_SEP; }
        else { b.iBitmap = d.img; b.idCommand = d.cmd;
               b.fsState = TBSTATE_ENABLED; b.fsStyle = TBSTYLE_BUTTON; }
        SendMessageA(g_hToolbar, TB_ADDBUTTONS, 1, (LPARAM)&b);
    }
    SendMessageA(g_hToolbar, TB_AUTOSIZE, 0, 0);
}

static const char *tooltipFor(int cmd)
{
    switch (cmd) {
        case ID_NEWTAB:   return "New query tab (Ctrl+T)";
        case ID_OPENFILE: return "Open .sql file (Ctrl+O)";
        case ID_SAVEFILE: return "Save (Ctrl+S)";
        case ID_REFRESH:  return "Refresh objects (re-run current filter)";
        case ID_EXECUTE:  return "Execute statement at cursor (F5)";
        case ID_RUNTAB:   return "Run whole tab as script (F8)";
        case ID_COMMIT:   return "Commit transaction";
        case ID_ROLLBACK: return "Rollback transaction";
        case ID_VLOOKUP:  return "VLOOKUP - match across datasets";
        case ID_PIVOT:    return "Pivot table from a dataset";
        default:          return "";
    }
}

// Paint the line-number strip to the left of the active editor. Numbers are
// pulled from the editor's own line metrics so they track scrolling exactly.
static LRESULT CALLBACK GutterProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_ERASEBKGND) return 1;            // fully painted in WM_PAINT
    if (m == WM_PAINT) {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        HBRUSH bg = CreateSolidBrush(g_theme.editorBg);
        FillRect(dc, &rc, bg); DeleteObject(bg);
        HPEN pen = CreatePen(PS_SOLID, 1, g_theme.dark ? RGB(70,70,70) : RGB(214,214,214));
        HPEN op = (HPEN)SelectObject(dc, pen);
        MoveToEx(dc, rc.right - 1, 0, nullptr); LineTo(dc, rc.right - 1, rc.bottom);
        SelectObject(dc, op); DeleteObject(pen);

        if (g_hEdit) {
            int first = (int)SendMessageA(g_hEdit, EM_GETFIRSTVISIBLELINE, 0, 0);
            int total = (int)SendMessageA(g_hEdit, EM_GETLINECOUNT, 0, 0);
            DWORD selA = 0, selB = 0;                 // caret's current line (for highlight)
            SendMessageA(g_hEdit, EM_GETSEL, (WPARAM)&selA, (LPARAM)&selB);
            int curLine = (int)SendMessageA(g_hEdit, EM_EXLINEFROMCHAR, 0, (LPARAM)selA);
            HFONT f  = (HFONT)SendMessageA(g_hEdit, WM_GETFONT, 0, 0);
            HFONT of = (HFONT)SelectObject(dc, f ? f : (HFONT)GetStockObject(DEFAULT_GUI_FONT));
            SetBkMode(dc, TRANSPARENT);
            COLORREF dim = g_theme.dark ? RGB(128,128,128) : RGB(150,150,150);
            for (int i = first; i < total; ++i) {
                int idx = (int)SendMessageA(g_hEdit, EM_LINEINDEX, i, 0);
                POINTL pt = { 0, 0 };
                SendMessageA(g_hEdit, EM_POSFROMCHAR, (WPARAM)&pt, (LPARAM)idx);
                if (pt.y > rc.bottom) break;
                SetTextColor(dc, (i == curLine) ? g_theme.accent : dim);   // active line stands out
                char num[16]; wsprintfA(num, "%d", i + 1);
                RECT lr = { 0, pt.y, rc.right - 6, pt.y + 28 };
                DrawTextA(dc, num, -1, &lr, DT_RIGHT | DT_TOP | DT_SINGLELINE);
            }
            SelectObject(dc, of);
        }
        EndPaint(h, &ps);
        return 0;
    }
    return DefWindowProcA(h, m, w, l);
}

// Gutter width sized to the current line count (min 2 digits) so it stays tight.
static int gutterWidth()
{
    if (!g_prefs.showGutter) return 0;             // hidden via Preferences
    int lines = g_hEdit ? (int)SendMessageA(g_hEdit, EM_GETLINECOUNT, 0, 0) : 1;
    if (lines < 1) lines = 1;
    int digits = 1; for (int n = lines; n >= 10; n /= 10) ++digits;
    if (digits < 2) digits = 2;
    static int dw = 0;
    if (dw == 0) {
        HDC dc = GetDC(g_hMain);
        if (dc) {
            HFONT of = g_hMono ? (HFONT)SelectObject(dc, g_hMono) : nullptr;
            SIZE sz = { 8, 0 }; GetTextExtentPoint32A(dc, "0", 1, &sz);
            dw = sz.cx > 0 ? sz.cx : 8;
            if (of) SelectObject(dc, of);
            ReleaseDC(g_hMain, dc);
        }
    }
    if (dw == 0) dw = 8;
    return digits * dw + 10;          // tighter padding for a cleaner look
}

// Build a 16x16 object-type glyph: a rounded tile in `col` with a white letter,
// on a magenta key colour so ImageList_AddMasked makes the corners transparent.
static HBITMAP makeTreeIcon(char letter, COLORREF col)
{
    HDC dc = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, 16, 16);
    HBITMAP old = (HBITMAP)SelectObject(mem, bmp);

    RECT full = { 0, 0, 16, 16 };
    HBRUSH key = CreateSolidBrush(RGB(255, 0, 255));
    FillRect(mem, &full, key); DeleteObject(key);

    HBRUSH b = CreateSolidBrush(col);
    HPEN   pen = CreatePen(PS_SOLID, 1, col);
    HBRUSH ob = (HBRUSH)SelectObject(mem, b);
    HPEN   op = (HPEN)SelectObject(mem, pen);
    RoundRect(mem, 1, 2, 15, 14, 6, 6);
    SelectObject(mem, ob); SelectObject(mem, op);
    DeleteObject(b); DeleteObject(pen);

    SetBkMode(mem, TRANSPARENT);
    SetTextColor(mem, RGB(255, 255, 255));
    HFONT f = CreateFontA(11, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET,
                          0, 0, 0, 0, "Segoe UI");
    HFONT of = (HFONT)SelectObject(mem, f);
    char s[2] = { letter, 0 };
    RECT tr = { 1, 1, 15, 15 };
    DrawTextA(mem, s, 1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(mem, of); DeleteObject(f);

    SelectObject(mem, old);
    DeleteDC(mem);
    ReleaseDC(nullptr, dc);
    return bmp;
}

static void createControls(HWND hwnd)
{
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE);
    g_hMain = hwnd;

    g_hFilter = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "",
        WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
        0, 0, 0, 0, hwnd, (HMENU)IDC_FILTER, hInst, nullptr);
    SendMessageW(g_hFilter, EM_SETCUEBANNER, TRUE, (LPARAM)L"Filter objects...");

    // Optional docked connections panel (top of the left pane). Visibility is
    // driven by the preference; double-click an entry to make it active.
    g_hConnList = CreateWindowExA(WS_EX_CLIENTEDGE, "LISTBOX", "",
        WS_CHILD | WS_CLIPSIBLINGS | LBS_NOTIFY | WS_VSCROLL | LBS_NOINTEGRALHEIGHT,
        0, 0, 0, 0, hwnd, (HMENU)IDC_CONNLIST, hInst, nullptr);

    // Per-type search: limit the filter to one object type instead of all.
    g_hFilterType = CreateWindowExA(0, "COMBOBOX", "",
        WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
        0, 0, 0, 0, hwnd, (HMENU)IDC_FILTERTYPE, hInst, nullptr);
    SendMessageA(g_hFilterType, CB_ADDSTRING, 0, (LPARAM)"All types");
    for (size_t i = 0; i < (sizeof(kCategories) / sizeof(kCategories[0])); ++i)
        SendMessageA(g_hFilterType, CB_ADDSTRING, 0, (LPARAM)kCategories[i][0]);
    SendMessageA(g_hFilterType, CB_SETCURSEL, 0, 0);

    g_hTree = CreateWindowExA(0, WC_TREEVIEWA, "",
        WS_CHILD | WS_VISIBLE | WS_BORDER |
        TVS_HASBUTTONS | TVS_LINESATROOT | TVS_SHOWSELALWAYS | TVS_TRACKSELECT,
        0, 0, 0, 0, hwnd, nullptr, hInst, nullptr);
    SetWindowTheme(g_hTree, L"Explorer", nullptr);   // modern chevrons, hover, spacing
    TreeView_SetExtendedStyle(g_hTree, TVS_EX_DOUBLEBUFFER, TVS_EX_DOUBLEBUFFER);
    {   // per-object-type icons (order matches kCategories)
        static const struct { char c; COLORREF col; } kIcons[] = {
            { 'T', RGB( 30, 110, 200) },   // Tables      blue
            { 'V', RGB( 40, 160,  90) },   // Views       green
            { 'P', RGB(140,  90, 200) },   // Procedures  purple
            { 'F', RGB(  0, 150, 160) },   // Functions   teal
            { 'K', RGB(220, 130,  40) },   // Packages    orange
            { 'S', RGB(200,  70,  70) },   // Sequences   red
            { 'G', RGB(150, 100,  60) },   // Triggers    brown
        };
        int n = (int)(sizeof(kIcons) / sizeof(kIcons[0]));
        HIMAGELIST il = ImageList_Create(16, 16, ILC_COLOR24 | ILC_MASK, n, 0);
        for (int i = 0; i < n; ++i) {
            HBITMAP bmp = makeTreeIcon(kIcons[i].c, kIcons[i].col);
            ImageList_AddMasked(il, bmp, RGB(255, 0, 255));
            DeleteObject(bmp);
        }
        TreeView_SetImageList(g_hTree, il, TVSIL_NORMAL);
    }

    {   // line-number gutter (one strip, tracks the active tab's editor)
        static bool gReg = false;
        if (!gReg) {
            WNDCLASSA wc; ZeroMemory(&wc, sizeof(wc));
            wc.lpfnWndProc = GutterProc; wc.hInstance = hInst;
            wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
            wc.lpszClassName = "DPGutter";
            RegisterClassA(&wc); gReg = true;
        }
        g_hGutter = CreateWindowExA(0, "DPGutter", "",
            WS_CHILD | WS_VISIBLE, 0, 0, 0, 0, hwnd, nullptr, hInst, nullptr);
    }

    g_hStatus = CreateWindowExA(0, STATUSCLASSNAMEA, "",
        WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP,
        0, 0, 0, 0, hwnd, nullptr, hInst, nullptr);

    g_hOutput = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "",
        WS_CHILD | WS_CLIPSIBLINGS | WS_VSCROLL | WS_HSCROLL |
        ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
        0, 0, 0, 0, hwnd, nullptr, hInst, nullptr);

    g_hMono = CreateFontA(-g_prefs.editFontPx, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        FIXED_PITCH | FF_MODERN, "Consolas");
    g_hUI = CreateFontA(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_SWISS, "Segoe UI");
    g_hUIBold = CreateFontA(-13, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_SWISS, "Segoe UI");

    createToolbar(hwnd);

    g_hTabs = CreateWindowExA(0, WC_TABCONTROLA, "",
        WS_CHILD | WS_VISIBLE | TCS_TABS | TCS_OWNERDRAWFIXED,
        0, 0, 0, 0, hwnd, nullptr, hInst, nullptr);
    TabCtrl_SetItemSize(g_hTabs, 110, kTabH - 2);
    TabCtrl_SetPadding(g_hTabs, 12, 4);
    g_tabsOldProc = (WNDPROC)SetWindowLongPtrA(g_hTabs, GWLP_WNDPROC, (LONG_PTR)TabBarProc);
    g_statusOldProc = (WNDPROC)SetWindowLongPtrA(g_hStatus, GWLP_WNDPROC, (LONG_PTR)StatusProc);

    // Modern font on the chrome controls (editor keeps the mono font).
    SendMessageA(g_hTree,   WM_SETFONT, (WPARAM)g_hUI, TRUE);
    SendMessageA(g_hStatus, WM_SETFONT, (WPARAM)g_hUI, TRUE);
    SendMessageA(g_hTabs,   WM_SETFONT, (WPARAM)g_hUI, TRUE);
    SendMessageA(g_hFilter, WM_SETFONT, (WPARAM)g_hUI, TRUE);
    if (g_hConnList) SendMessageA(g_hConnList, WM_SETFONT, (WPARAM)g_hUI, TRUE);
    if (g_hFilterType) SendMessageA(g_hFilterType, WM_SETFONT, (WPARAM)g_hUI, TRUE);
    SendMessageA(g_hOutput, WM_SETFONT, (WPARAM)g_hMono, TRUE);
    g_outOldProc = (WNDPROC)SetWindowLongPtrA(g_hOutput, GWLP_WNDPROC, (LONG_PTR)OutputProc);

    g_hCharBar = CreateWindowExA(0, "STATIC", "",
        WS_CHILD | SS_RIGHT | SS_CENTERIMAGE, 0, 0, 0, 0, hwnd, nullptr, hInst, nullptr);
    SendMessageA(g_hCharBar, WM_SETFONT, (WPARAM)g_hUI, TRUE);

    // Small close 'X' overlays for the dockable panes (shown only while docked).
    g_hMsgClose = CreateWindowExA(0, "BUTTON", "X",
        WS_CHILD | WS_CLIPSIBLINGS | BS_PUSHBUTTON | BS_FLAT,
        0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)ID_MSGPANE_CLOSE, hInst, nullptr);
    SendMessageA(g_hMsgClose, WM_SETFONT, (WPARAM)g_hUI, TRUE);
    g_hConnClose = CreateWindowExA(0, "BUTTON", "X",
        WS_CHILD | WS_CLIPSIBLINGS | BS_PUSHBUTTON | BS_FLAT,
        0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)ID_CONNPANE_CLOSE, hInst, nullptr);
    SendMessageA(g_hConnClose, WM_SETFONT, (WPARAM)g_hUI, TRUE);

    // First real tab, then a trailing "+" item used to add tabs.
    Tab *t = createTabControls(hwnd);
    g_tabs.push_back(t);
    TCITEMA ti; ZeroMemory(&ti, sizeof(ti));
    ti.mask = TCIF_TEXT; ti.pszText = (LPSTR)"Query 1";
    TabCtrl_InsertItem(g_hTabs, 0, &ti);
    ti.pszText = (LPSTR)" + ";
    TabCtrl_InsertItem(g_hTabs, 1, &ti);   // the "+" pseudo-tab
    switchTab(0);

    setStatus("Not connected");
}

static void layout(HWND hwnd)
{
    RECT rc; GetClientRect(hwnd, &rc);
    SendMessageA(g_hStatus, WM_SIZE, 0, 0);

    RECT sb; GetWindowRect(g_hStatus, &sb);
    const int statusH = sb.bottom - sb.top;
    const int W = rc.right;
    const int H = rc.bottom - statusH;

    int sbParts[4] = { W - 430, W - 230, W - 110, -1 };   // message | connection | rows | Ln/Col
    SendMessageA(g_hStatus, SB_SETPARTS, 4, (LPARAM)sbParts);

    // Toolbar spans the full width at the very top.
    if (g_hToolbar) MoveWindow(g_hToolbar, 0, 0, W, kToolH, TRUE);
    const int top = kToolH;                       // everything else starts below it

    if (g_treeW < 80)      g_treeW = 80;          // keep panes usable
    if (g_treeW > W - 200) g_treeW = W - 200;
    if (g_editRatio < 0.1) g_editRatio = 0.1;
    if (g_editRatio > 0.9) g_editRatio = 0.9;

    const int treeW   = g_treeW;
    const int rightX  = treeW + kGutter;
    const int rightW  = W - rightX;
    const int filterH = 22;
    const int workH   = H - top;

    int comboW = treeW * 9 / 20;            // ~45% for the type selector
    if (comboW < 64)  comboW = 64;
    if (comboW > 120) comboW = 120;
    if (comboW > treeW - 60) comboW = (treeW > 100) ? treeW - 60 : treeW / 2;
    int editX = comboW + 2;
    // Optional docked connections panel at the very top of the left pane.
    int connH = 0;
    if (g_prefs.dockConns && g_hConnList) {
        if (g_connH < 48) g_connH = 48;
        if (g_connH > workH - 90) g_connH = (workH > 140) ? workH - 90 : workH / 3;
        connH = g_connH;
        MoveWindow(g_hConnList, 0, top, treeW, connH, TRUE);
        ShowWindow(g_hConnList, SW_SHOW);
        if (g_hConnClose) {
            int bw = 18, bh = 16, sbw = GetSystemMetrics(SM_CXVSCROLL);
            MoveWindow(g_hConnClose, treeW - bw - sbw - 2, top + 2, bw, bh, TRUE);
            SetWindowPos(g_hConnClose, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
            ShowWindow(g_hConnClose, SW_SHOW);
        }
    } else if (g_hConnList) {
        ShowWindow(g_hConnList, SW_HIDE);
        if (g_hConnClose) ShowWindow(g_hConnClose, SW_HIDE);
    }
    const int ftop = top + (connH ? connH + kGutter : 0);     // filter row start (gap = divider)
    if (g_hFilterType) MoveWindow(g_hFilterType, 0, ftop, comboW, 240, TRUE); // 240 = dropdown height
    MoveWindow(g_hFilter, editX, ftop, treeW - editX, filterH, TRUE);
    MoveWindow(g_hTree, 0, ftop + filterH + 2, treeW, workH - (ftop - top) - filterH - 2, TRUE);

    // Tab bar across the top of the work area; active tab's controls below it.
    MoveWindow(g_hTabs, rightX, top, rightW, kTabH, TRUE);
    const int belowY = top + kTabH + 2;
    const int availH = H - belowY;
    int editH;
    if (g_paneMode == 1)      editH = availH;                     // editor maximized
    else if (g_paneMode == 2) editH = 0;                         // results maximized
    else                      editH = (int)(availH * g_editRatio);
    int listTop = belowY + editH + kGutter;
    int belowEditor = availH - editH - kGutter;     // space for list (+ output)
    if (belowEditor < 0) { belowEditor = 0; listTop = belowY + availH; }
    int outH = (g_prefs.captureOutput && !g_outputFloating) ? g_outputH : 0;
    int listH = belowEditor;
    if (outH > 0) {
        if (outH > belowEditor - 60) outH = (belowEditor > 100) ? belowEditor - 60 : 0;
        if (outH < 40 && outH > 0) outH = 40;
        if (outH > 0) listH = belowEditor - outH - kGutter;
    }
    if (listH < 0) listH = 0;
    int gw = (editH > 0) ? gutterWidth() : 0;   // gutter tracks logical lines, so it
                                                // works with word wrap on too
    if (g_hGutter) { ShowWindow(g_hGutter, gw > 0 ? SW_SHOW : SW_HIDE);
                     MoveWindow(g_hGutter, rightX, belowY, gw, editH, TRUE); }
    if (g_hEdit) MoveWindow(g_hEdit, rightX + gw, belowY, rightW - gw, editH, TRUE);
    if (g_hGutter) InvalidateRect(g_hGutter, nullptr, FALSE);
    if (g_hCharBar) {                                   // overlay at the editor's top-right
        int cbW = 240, cbH = 18, sb = GetSystemMetrics(SM_CXVSCROLL);
        if (g_prefs.charCount && editH > cbH + 2) {
            MoveWindow(g_hCharBar, rightX + rightW - gw - cbW - sb - 2, belowY + 1, cbW, cbH, TRUE);
            SetWindowPos(g_hCharBar, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
            ShowWindow(g_hCharBar, SW_SHOW);
        } else {
            ShowWindow(g_hCharBar, SW_HIDE);
        }
    }
    if (g_hList) MoveWindow(g_hList, rightX, listTop, rightW, listH, TRUE);
    if (g_hOutput && !g_outputFloating) {
        if (outH > 0) {
            int msgTop = listTop + listH + kGutter;
            MoveWindow(g_hOutput, rightX, msgTop, rightW, outH, TRUE);
            ShowWindow(g_hOutput, SW_SHOW);
            if (g_hMsgClose) {
                int bw = 18, bh = 16, sbw = GetSystemMetrics(SM_CXVSCROLL);
                MoveWindow(g_hMsgClose, rightX + rightW - bw - sbw - 2, msgTop + 2, bw, bh, TRUE);
                SetWindowPos(g_hMsgClose, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
                ShowWindow(g_hMsgClose, SW_SHOW);
            }
        } else {
            ShowWindow(g_hOutput, SW_HIDE);
            if (g_hMsgClose) ShowWindow(g_hMsgClose, SW_HIDE);
        }
    } else if (g_hMsgClose) {
        ShowWindow(g_hMsgClose, SW_HIDE);   // floating pane has its own native close box
    }
}

// ---- editor zoom / word-wrap / character-count helpers -------------------
// Recreate the editor font at the current zoom size and apply it everywhere.
static void applyEditorFont()
{
    if (g_prefs.editFontPx < 8)  g_prefs.editFontPx = 8;
    if (g_prefs.editFontPx > 48) g_prefs.editFontPx = 48;
    HFONT old = g_hMono;
    g_hMono = CreateFontA(-g_prefs.editFontPx, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        FIXED_PITCH | FF_MODERN, "Consolas");
    for (auto *t : g_tabs) if (t && t->edit) SendMessageA(t->edit, WM_SETFONT, (WPARAM)g_hMono, TRUE);
    if (g_hOutput) SendMessageA(g_hOutput, WM_SETFONT, (WPARAM)g_hMono, TRUE);
    if (old) DeleteObject(old);
    layout(g_hMain);
    if (g_hGutter) InvalidateRect(g_hGutter, nullptr, TRUE);
    for (auto *t : g_tabs) if (t && t->edit) InvalidateRect(t->edit, nullptr, TRUE);
    char b[64]; wsprintfA(b, "Zoom: editor font %d px", g_prefs.editFontPx); setStatus(b);
}

// Toggle word-wrap on every editor.  Wrapping to the window width means no more
// horizontal scrollbar; the gutter is auto-hidden in layout while wrapping
// because wrapped lines no longer map 1:1 to gutter line numbers.
static void applyWordWrap()
{
    for (auto *t : g_tabs) if (t && t->edit)
        SendMessageA(t->edit, EM_SETTARGETDEVICE, 0, g_prefs.wordWrap ? 0 : 1);
    layout(g_hMain);
}

// Refresh the character-count bar (chars / words / lines) and show/hide it.
static void updateCharCount()
{
    if (!g_hCharBar) return;
    if (!g_prefs.charCount) { ShowWindow(g_hCharBar, SW_HIDE); return; }
    std::string s = editorText();
    long chars = 0, words = 0, lines = 1; bool inWord = false;
    for (char c : s) {
        if (c == '\r') continue;                       // ignore the CR of CRLF
        if (c == '\n') ++lines;
        ++chars;
        if (isspace((unsigned char)c)) inWord = false;
        else if (!inWord) { inWord = true; ++words; }
    }
    char buf[160];
    wsprintfA(buf, "Chars: %ld    Words: %ld    Lines: %ld  ", chars, words, lines);
    SetWindowTextA(g_hCharBar, buf);
    ShowWindow(g_hCharBar, SW_SHOW);
    InvalidateRect(g_hCharBar, nullptr, TRUE);
}

// Print the active editor via the RichEdit EM_FORMATRANGE page protocol.
static void printEditor(HWND owner)
{
    if (!g_hEdit) return;
    PRINTDLGA pd; ZeroMemory(&pd, sizeof(pd));
    pd.lStructSize = sizeof(pd); pd.hwndOwner = owner;
    pd.Flags = PD_RETURNDC | PD_NOPAGENUMS | PD_NOSELECTION;
    if (!PrintDlgA(&pd)) return;                        // user cancelled or no printer
    HDC hdc = pd.hDC; if (!hdc) return;

    DOCINFOA di; ZeroMemory(&di, sizeof(di)); di.cbSize = sizeof(di); di.lpszDocName = "DPSQLStudio";
    if (StartDocA(hdc, &di) <= 0) { DeleteDC(hdc); return; }

    int dxPx = GetDeviceCaps(hdc, HORZRES), dyPx = GetDeviceCaps(hdc, VERTRES);
    int lpx  = GetDeviceCaps(hdc, LOGPIXELSX), lpy = GetDeviceCaps(hdc, LOGPIXELSY);
    RECT rcPage = { 0, 0, (LONG)(dxPx * 1440.0 / lpx), (LONG)(dyPx * 1440.0 / lpy) };  // twips
    LONG m = 1440;                                      // 1-inch margins
    RECT rc = { m, m, rcPage.right - m, rcPage.bottom - m };

    FORMATRANGE fr; ZeroMemory(&fr, sizeof(fr));
    fr.hdc = fr.hdcTarget = hdc; fr.rc = rc; fr.rcPage = rcPage;
    LONG textLen = (LONG)GetWindowTextLengthA(g_hEdit);
    fr.chrg.cpMin = 0; fr.chrg.cpMax = -1;

    SendMessageA(g_hEdit, EM_FORMATRANGE, FALSE, 0);
    LONG next = 0; int guard = 0;
    do {
        StartPage(hdc);
        next = (LONG)SendMessageA(g_hEdit, EM_FORMATRANGE, TRUE, (LPARAM)&fr);
        EndPage(hdc);
        fr.chrg.cpMin = next;
    } while (next < textLen && next > 0 && ++guard < 1000);

    SendMessageA(g_hEdit, EM_FORMATRANGE, FALSE, 0);    // free the cache
    EndDoc(hdc); DeleteDC(hdc);
    setStatus("Sent to printer.");
}

// ---- Undock / re-dock the messages pane into a floating window -----------
static void redockOutput()
{
    if (!g_outputFloating) return;
    SetParent(g_hOutput, g_hMain);
    g_outputFloating = false;
    if (g_hOutputFloat) { DestroyWindow(g_hOutputFloat); g_hOutputFloat = nullptr; }
    layout(g_hMain);
}
static LRESULT CALLBACK MsgFloatProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_SIZE) {
        if (g_hOutput && GetParent(g_hOutput) == h) {
            RECT rc; GetClientRect(h, &rc);
            MoveWindow(g_hOutput, 0, 0, rc.right, rc.bottom, TRUE);
        }
        return 0;
    }
    if (m == WM_CLOSE) { redockOutput(); return 0; }   // closing re-docks, never destroys the pane
    return DefWindowProc(h, m, w, l);
}
static void floatOutput()
{
    if (g_outputFloating || !g_hOutput) return;
    static bool regd = false; HINSTANCE hi = GetModuleHandle(nullptr);
    if (!regd) {
        WNDCLASSA wc; ZeroMemory(&wc, sizeof(wc));
        wc.lpfnWndProc = MsgFloatProc; wc.hInstance = hi;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
        wc.lpszClassName = "DPMsgFloat";
        RegisterClassA(&wc); regd = true;
    }
    g_hOutputFloat = CreateWindowExA(0, "DPMsgFloat", "Messages  (close to re-dock)",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT, 640, 280,
        g_hMain, nullptr, hi, nullptr);
    if (!g_hOutputFloat) return;
    SetParent(g_hOutput, g_hOutputFloat);
    g_outputFloating = true;
    ShowWindow(g_hOutput, SW_SHOW);
    RECT rc; GetClientRect(g_hOutputFloat, &rc);
    MoveWindow(g_hOutput, 0, 0, rc.right, rc.bottom, TRUE);
    layout(g_hMain);                                   // main reclaims the docked strip
}
static void toggleFloatOutput()
{
    if (g_outputFloating) redockOutput(); else floatOutput();
}

// Make the Messages pane match preferences: it shows only when "Show Messages
// pane" (captureOutput) is on, floating vs docked per floatMessages. This stops
// an empty floating window from popping up on startup when the pane isn't wanted.
static void syncMessagesPane()
{
    if (g_prefs.captureOutput && g_prefs.floatMessages) {
        if (!g_outputFloating) floatOutput();
    } else if (g_outputFloating) {
        redockOutput();          // un-float; layout() then hides it if captureOutput is off
    }
    if (g_hMain) {
        layout(g_hMain);
        CheckMenuItem(GetMenu(g_hMain), ID_TOGGLE_OUTPUT,
                      MF_BYCOMMAND | (g_prefs.captureOutput ? MF_CHECKED : MF_UNCHECKED));
        CheckMenuItem(GetMenu(g_hMain), ID_FLOAT_OUTPUT,
                      MF_BYCOMMAND | (g_outputFloating ? MF_CHECKED : MF_UNCHECKED));
    }
}

// True for identifier-style columns (ORDER_ID, PRODUCT_ID, EMP_NO, xxx_CODE, ...).
// These are numeric by type but are keys, not measures, so we show them as plain
// numbers (no thousands grouping) and left-aligned. Governed by g_prefs.plainIds.
static bool isIdColumn(const std::string &name)
{
    std::string u; u.reserve(name.size());
    for (char c : name) u += (char)toupper((unsigned char)c);
    auto ends = [&](const char *s) {
        size_t n = strlen(s);
        return u.size() >= n && u.compare(u.size() - n, n, s) == 0;
    };
    return u == "ID" || ends("_ID") || ends("_NO") || ends("_NUM") ||
           ends("_CODE") || ends("_KEY");
}

static void showResult(const QueryResult &r)
{
    if (g_cellEdit) commitCellEdit(false);   // discard any in-flight edit
    g_dirtyCells.clear();                    // highlights are per result view
    g_newRowActive = false; g_newRowIndex = -1;   // any unsaved new row is per-view
    ListView_DeleteAllItems(g_hList);
    while (ListView_DeleteColumn(g_hList, 0)) {}   // remove ALL old columns reliably

    if (!r.isSelect) {
        setStatus(r.message.c_str());
        if (g_hStatus) SendMessageA(g_hStatus, SB_SETTEXTA, 2, (LPARAM)"");
        return;
    }

    // Decide which columns are numeric (sample up to 100 rows).
    std::vector<bool> numCol(r.columns.size(), false);
    std::vector<bool> idCol(r.columns.size(), false);   // identifier-style numeric cols
    for (size_t c = 0; c < r.columns.size(); ++c) {
        bool any = false, allNum = true;
        size_t lim = r.rows.size() < 100 ? r.rows.size() : 100;
        for (size_t row = 0; row < lim; ++row) {
            if (c >= r.rows[row].size()) continue;
            const std::string &v = r.rows[row][c];
            if (v.empty()) continue;
            any = true;
            if (!looksNumeric(v)) { allNum = false; break; }
        }
        numCol[c] = any && allNum;
        idCol[c]  = numCol[c] && g_prefs.plainIds && isIdColumn(r.columns[c]);
    }

    // Hidden 0-width column 0: lets real columns (now at 1+) honor right-align,
    // since a report ListView always left-aligns its column 0.
    LVCOLUMNA dummy; ZeroMemory(&dummy, sizeof(dummy));
    dummy.mask = LVCF_WIDTH; dummy.cx = 0;
    ListView_InsertColumn(g_hList, 0, &dummy);

    LVCOLUMNA col; ZeroMemory(&col, sizeof(col));
    col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
    col.cx = 130;
    for (size_t c = 0; c < r.columns.size(); ++c) {
        col.pszText = (LPSTR)r.columns[c].c_str();
        col.fmt = (numCol[c] && !idCol[c]) ? LVCFMT_RIGHT : LVCFMT_LEFT;   // IDs stay left
        ListView_InsertColumn(g_hList, (int)c + 1, &col);     // real cols start at 1
    }
    for (size_t row = 0; row < r.rows.size(); ++row) {
        LVITEMA it; ZeroMemory(&it, sizeof(it));
        it.mask = LVIF_TEXT;
        it.iItem = (int)row;
        it.pszText = (LPSTR)"";                                // hidden col 0
        ListView_InsertItem(g_hList, &it);
        for (size_t c = 0; c < r.rows[row].size(); ++c) {
            std::string cell = r.rows[row][c];
            if (cell == "(null)") { if (g_prefs.nullBlank) cell.clear(); }  // display only
            else if (!idCol[c]) cell = formatNumber(cell);                  // IDs shown as-is
            ListView_SetItemText(g_hList, (int)row, (int)c + 1, (LPSTR)cell.c_str());
        }
    }
    for (size_t c = 0; c <= r.columns.size(); ++c)   // size each col to its content
        ListView_SetColumnWidth(g_hList, (int)c, LVSCW_AUTOSIZE_USEHEADER);
    ListView_SetColumnWidth(g_hList, 0, 0);          // keep dummy col hidden
    // Win32 quirk: AUTOSIZE_USEHEADER on the LAST column stretches it to fill
    // the whole control. Re-size the last data column to max(content, header)
    // so it stops at its data instead of running to the right edge.
    if (!r.columns.empty()) {
        int last = (int)r.columns.size();            // data cols live at 1..N
        ListView_SetColumnWidth(g_hList, last, LVSCW_AUTOSIZE);
        int wContent = ListView_GetColumnWidth(g_hList, last);
        int wHeader = 0;
        HDC dc = GetDC(g_hList);
        if (dc) {
            HFONT f = (HFONT)SendMessageA(g_hList, WM_GETFONT, 0, 0);
            HFONT of = f ? (HFONT)SelectObject(dc, f) : nullptr;
            const std::string &h = r.columns.back();
            SIZE sz{0, 0};
            GetTextExtentPoint32A(dc, h.c_str(), (int)h.size(), &sz);
            wHeader = sz.cx + 24;                     // padding for margins/sort arrow
            if (of) SelectObject(dc, of);
            ReleaseDC(g_hList, dc);
        }
        ListView_SetColumnWidth(g_hList, last, wContent > wHeader ? wContent : wHeader);
    }
    if (r.truncated) {
        std::string m = r.message + "  (row limit reached - more rows exist; set a higher/blank limit in Preferences)";
        setStatus(m.c_str());
    } else {
        setStatus(r.message.c_str());
    }
    if (g_hStatus) {                                  // status pane 2: row count
        char rb[64];
        if (r.truncated) wsprintfA(rb, "%d rows (capped)", (int)r.rows.size());
        else             wsprintfA(rb, "%d rows", (int)r.rows.size());
        SendMessageA(g_hStatus, SB_SETTEXTA, 2, (LPARAM)rb);
    }
}

// Read the whole editor as a string.
static std::string editorText()
{
    int len = GetWindowTextLengthA(g_hEdit);
    std::vector<char> buf(len + 1, '\0');
    GetWindowTextA(g_hEdit, buf.data(), len + 1);
    return std::string(buf.data());
}

static void showTextViewer(HWND, const std::string &, const std::string &); // fwd
static std::string toCrlf(const std::string &s);                            // fwd

// ---- SQL keywords (for highlight, auto-uppercase, formatting) ----
static const char *kSqlKeywords[] = {
    "SELECT","FROM","WHERE","AND","OR","NOT","NULL","IS","IN","LIKE","BETWEEN",
    "GROUP","BY","HAVING","ORDER","ASC","DESC","INSERT","INTO","VALUES","UPDATE",
    "SET","DELETE","CREATE","TABLE","VIEW","INDEX","DROP","ALTER","ADD","COLUMN",
    "JOIN","INNER","LEFT","RIGHT","OUTER","FULL","ON","UNION","ALL","DISTINCT",
    "AS","COUNT","SUM","AVG","MIN","MAX","CASE","WHEN","THEN","ELSE","END",
    "COMMIT","ROLLBACK","GRANT","REVOKE","PRIMARY","KEY","FOREIGN","REFERENCES",
    "DEFAULT","CONSTRAINT","UNIQUE","CHECK","SEQUENCE","TRIGGER","PROCEDURE",
    "FUNCTION","PACKAGE","BEGIN","DECLARE","EXCEPTION","LOOP","FOR","WHILE","IF",
    "ELSIF","RETURN","NUMBER","VARCHAR2","CHAR","DATE","TIMESTAMP","CLOB","BLOB",
    "INTEGER","DUAL","EXISTS","WITH","OVER","PARTITION","ROWNUM","SYSDATE"
};

static bool isSqlKeyword(const std::string &upper)
{
    for (auto k : kSqlKeywords) if (upper == k) return true;
    return false;
}

static std::string upperStr(const std::string &s)
{
    std::string o = s;
    for (char &c : o) c = (char)toupper((unsigned char)c);
    return o;
}

// Color SQL keywords blue (and optionally uppercase them). Skips strings/comments.
static void applySyntax(HWND edit, int dirtyLine)
{
    if (!g_prefs.highlight && !g_prefs.autoUpper) return;
    std::string text;
    {
        int len = GetWindowTextLengthA(edit);
        std::vector<char> buf(len + 1, '\0');
        GetWindowTextA(edit, buf.data(), len + 1);
        text.assign(buf.data());
    }
    DWORD selA = 0, selB = 0;
    SendMessageA(edit, EM_GETSEL, (WPARAM)&selA, (LPARAM)&selB);
    // Remember where the user is scrolled. Restoring the selection at the end
    // (EM_SETSEL) scrolls the caret into view; on a scroll-triggered re-highlight
    // that would yank the viewport back to the caret -- the "thumb snaps back /
    // won't let me scroll" bug. We re-pin the viewport after the restore so the
    // scroll position the user chose stays put.
    int firstVisBefore = (int)SendMessageA(edit, EM_GETFIRSTVISIBLELINE, 0, 0);
    g_suppressChange = true;
    SendMessageA(edit, WM_SETREDRAW, FALSE, 0);

    // (the foreground reset happens below, limited to the visible window on big files)
    CHARFORMAT2A cf; ZeroMemory(&cf, sizeof(cf));
    cf.cbSize = sizeof(cf); cf.dwMask = CFM_COLOR; cf.crTextColor = g_theme.editorFg;

    // Token colours, derived from the active theme so every theme gets richer
    // highlighting (keyword, function, string, number, comment).
    auto blend = [](COLORREF a, COLORREF b, int pct)->COLORREF{
        return RGB((GetRValue(a)*pct + GetRValue(b)*(100-pct))/100,
                   (GetGValue(a)*pct + GetGValue(b)*(100-pct))/100,
                   (GetBValue(a)*pct + GetBValue(b)*(100-pct))/100);
    };
    COLORREF cKw  = g_theme.kwColor;
    COLORREF cFn  = g_theme.accent;
    COLORREF cStr = g_theme.dark ? RGB(158,206,106) : RGB(22,120,40);
    COLORREF cNum = g_theme.dark ? RGB(224,164,88)  : RGB(150,90,10);
    COLORREF cCom = blend(g_theme.editorFg, g_theme.editorBg, 62);   // muted but readable

    CHARFORMAT2A pf; ZeroMemory(&pf, sizeof(pf)); pf.cbSize = sizeof(pf); pf.dwMask = CFM_COLOR;
    // GetWindowText returns "\r\n" line breaks (2 chars), but RichEdit's EM_SETSEL
    // counts each break as 1 char. Map byte offsets in 'text' to control positions
    // by subtracting the breaks before them, or EM_SETSEL targets the wrong range
    // on lines 2+ (which previously corrupted keywords into things like "sSELECT").
    size_t n = text.size();
    std::vector<int> nlBefore(n + 1, 0);
    for (size_t k = 0; k < n; ++k) nlBefore[k + 1] = nlBefore[k] + (text[k] == '\n' ? 1 : 0);
    auto cpos = [&](size_t p) -> int { return (int)(p - (size_t)nlBefore[p]); };
    auto paint = [&](size_t a, size_t b, COLORREF col){
        pf.crTextColor = col;
        SendMessageA(edit, EM_SETSEL, cpos(a), cpos(b));
        SendMessageA(edit, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&pf);
    };

    // Three painting modes, all sharing the whole-text tokenize above so multi-line
    // comments/strings stay correct:
    //   * dirtyLine >= 0  -> incremental: repaint ONLY the edited line (+/-1). Used
    //                        while typing so untouched lines never flicker/recolour.
    //   * large file      -> repaint the visible window (scrolling re-runs it).
    //   * otherwise       -> repaint everything.
    std::vector<size_t> lineStart; lineStart.push_back(0);
    for (size_t k = 0; k < n; ++k) if (text[k] == '\n') lineStart.push_back(k + 1);
    int totalLines = (int)lineStart.size();          // line count, always >= 1
    size_t winA = 0, winB = n;
    const size_t FULL_LIMIT = 50000;            // ~1200 lines: recolour everything
    bool windowed = false;

    if (dirtyLine >= 0) {
        int dl = dirtyLine; if (dl > totalLines - 1) dl = totalLines - 1; if (dl < 0) dl = 0;
        int la = dl > 0 ? dl - 1 : 0;           // also refresh the line above (split/join)
        int lb = dl + 2;                        // exclusive upper bound
        size_t ra = lineStart[la];
        size_t rb = (lb < totalLines) ? lineStart[lb] : n;
        // If the edited line carries a block-comment marker, a one-line repaint can
        // leave the lines below mis-coloured, so fall back to a full/window repaint.
        bool marker = false;
        for (size_t k = ra; k + 1 < rb; ++k) {
            if (text[k] == '/' && text[k + 1] == '*') { marker = true; break; }
            if (text[k] == '*' && text[k + 1] == '/') { marker = true; break; }
        }
        if (!marker) { winA = ra; winB = rb; windowed = true; }
    }
    if (!windowed && n > FULL_LIMIT) {
        int topLine = (int)SendMessageA(edit, EM_GETFIRSTVISIBLELINE, 0, 0);
        RECT rc; GetClientRect(edit, &rc);
        int lineH = g_prefs.editFontPx + 4; if (lineH < 10) lineH = 16;
        int vis   = (rc.bottom - rc.top) / lineH;
        int total = totalLines;
        int a = topLine - 30;        if (a < 0) a = 0;
        if (a > total - 1) a = total - 1;           // a must be a valid index into lineStart
        int b = topLine + vis + 60;                 // b may legitimately reach past the end
        winA = lineStart[a];
        winB = (b >= total) ? n : lineStart[b];     // only index when b is in range
    }
    auto inWin = [&](size_t a, size_t b){ return b > winA && a < winB; };

    SendMessageA(edit, EM_SETSEL, cpos(winA), cpos(winB));   // reset the window to fg
    SendMessageA(edit, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);

    size_t i = 0;
    while (i < n) {
        char c = text[i], nx = (i + 1 < n) ? text[i + 1] : '\0';
        if (c == '-' && nx == '-') {                                  // line comment
            size_t s = i; i += 2; while (i < n && text[i] != '\n') ++i;
            if (g_prefs.highlight && inWin(s, i)) paint(s, i, cCom);
            continue;
        }
        if (c == '/' && nx == '*') {                                  // block comment
            size_t s = i; i += 2;
            while (i < n && !(text[i] == '*' && i + 1 < n && text[i + 1] == '/')) ++i;
            if (i < n) i += 2;
            if (g_prefs.highlight && inWin(s, i)) paint(s, i, cCom);
            continue;
        }
        if (c == '\'') {                                              // string literal
            size_t s = i; ++i; while (i < n && text[i] != '\'') ++i; if (i < n) ++i;
            if (g_prefs.highlight && inWin(s, i)) paint(s, i, cStr);
            continue;
        }
        if (c == '"') {                                              // quoted identifier
            size_t s = i; ++i; while (i < n && text[i] != '"') ++i; if (i < n) ++i;
            if (g_prefs.highlight && inWin(s, i)) paint(s, i, cStr);
            continue;
        }
        if (isdigit((unsigned char)c)) {                             // numeric literal
            size_t s = i; while (i < n && (isdigit((unsigned char)text[i]) || text[i] == '.')) ++i;
            if (g_prefs.highlight && inWin(s, i)) paint(s, i, cNum);
            continue;
        }
        if (isalpha((unsigned char)c) || c == '_') {                 // word: keyword / function / plain
            size_t s = i;
            while (i < n && (isalnum((unsigned char)text[i]) || text[i] == '_')) ++i;
            std::string tok = text.substr(s, i - s);
            std::string up = upperStr(tok);
            if (isSqlKeyword(up)) {
                if (g_prefs.autoUpper && tok != up && inWin(s, i)) {
                    SendMessageA(edit, EM_SETSEL, cpos(s), cpos(i));
                    SendMessageA(edit, EM_REPLACESEL, FALSE, (LPARAM)up.c_str());
                }
                if (g_prefs.highlight && inWin(s, i)) paint(s, i, cKw);
            } else if (g_prefs.highlight && inWin(s, i)) {
                size_t j = i; while (j < n && (text[j] == ' ' || text[j] == '\t')) ++j;
                if (j < n && text[j] == '(') paint(s, i, cFn);       // a call: name(...)
            }
            continue;
        }
        ++i;
    }
    SendMessageA(edit, EM_SETSEL, selA, selB);          // restore caret
    // EM_SETSEL above may have scrolled the (off-screen) caret into view; put the
    // viewport back exactly where the user had it. Redraw is still off, so there is
    // no flicker -- the user never sees the intermediate jump.
    int firstVisAfter = (int)SendMessageA(edit, EM_GETFIRSTVISIBLELINE, 0, 0);
    if (firstVisAfter != firstVisBefore)
        SendMessageA(edit, EM_LINESCROLL, 0, (LPARAM)(firstVisBefore - firstVisAfter));
    SendMessageA(edit, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(edit, nullptr, TRUE);
    g_suppressChange = false;
}

// Lightweight structural validation: balanced () and terminated '...' / "..." /* */.
// (Real syntax checking is Oracle's job on execute / Explain Plan; this just
// catches the common copy-paste breakages before formatting a long script.)
static std::string sqlStructuralIssue(const std::string &in)
{
    int paren = 0, line = 1; bool inSq=false, inDq=false, inLine=false, inBlk=false;
    int sqLine=0, dqLine=0, blkLine=0, parenLine=0;
    for (size_t i=0;i<in.size();++i){
        char c=in[i], nx=(i+1<in.size())?in[i+1]:'\0';
        if (c=='\n'){ ++line; if(inLine) inLine=false; continue; }
        if (inLine) continue;
        if (inBlk){ if(c=='*'&&nx=='/'){ inBlk=false; ++i; } continue; }
        if (inSq){ if(c=='\''){ if(nx=='\''){++i;continue;} inSq=false; } continue; }
        if (inDq){ if(c=='"') inDq=false; continue; }
        if (c=='-'&&nx=='-'){ inLine=true; ++i; continue; }
        if (c=='/'&&nx=='*'){ inBlk=true; blkLine=line; ++i; continue; }
        if (c=='\''){ inSq=true; sqLine=line; continue; }
        if (c=='"'){ inDq=true; dqLine=line; continue; }
        if (c=='('){ if(paren==0) parenLine=line; ++paren; }
        else if (c==')'){ if(paren==0) return "Unmatched ')' on line " + std::to_string(line) + "."; --paren; }
    }
    if (inSq)  return "Unterminated quoted text (') starting on line " + std::to_string(sqLine) + ".";
    if (inDq)  return "Unterminated quoted name (\") starting on line " + std::to_string(dqLine) + ".";
    if (inBlk) return "Unterminated /* block comment */ starting on line " + std::to_string(blkLine) + ".";
    if (paren>0) return std::to_string(paren) + " unclosed '(' (first on line " + std::to_string(parenLine) + ").";
    return "";
}


// ---- Rich-edit coordinate helpers -----------------------------------------
// EM_GETSEL / EM_EXLINEFROMCHAR positions count each line break as ONE char,
// but GetWindowText returns "\r\n" (TWO chars) per break. Any code that takes a
// caret/selection position and indexes the GetWindowText string must convert,
// or it slices the wrong range on every line after the first.
static size_t ctrlToByte(const std::string &s, size_t ctrlPos)
{
    size_t b = 0, c = 0;
    while (b < s.size() && c < ctrlPos) {
        if (s[b] == '\r' && b + 1 < s.size() && s[b + 1] == '\n') b += 2;  // CRLF = 1 ctrl char
        else b += 1;
        ++c;
    }
    return b;
}
static size_t byteToCtrl(const std::string &s, size_t bytePos)
{
    size_t b = 0, c = 0;
    while (b < s.size() && b < bytePos) {
        if (s[b] == '\r' && b + 1 < s.size() && s[b + 1] == '\n') b += 2;
        else b += 1;
        ++c;
    }
    return c;
}

// The text of the line the caret is on (for ';'-off / Ctrl+Enter execution).
static std::string currentLineText()
{
    DWORD a = 0, b = 0;
    SendMessageA(g_hEdit, EM_GETSEL, (WPARAM)&a, (LPARAM)&b);
    int line = (int)SendMessageA(g_hEdit, EM_EXLINEFROMCHAR, 0, (LPARAM)a);
    int start = (int)SendMessageA(g_hEdit, EM_LINEINDEX, line, 0);
    int len   = (int)SendMessageA(g_hEdit, EM_LINELENGTH, start, 0);
    std::string all = editorText();
    size_t bStart = ctrlToByte(all, (size_t)start);     // control -> byte offset
    if (bStart > all.size()) return "";
    return all.substr(bStart, len);   // a single line has no CRLF, so len is exact
}

// Split a script into individual statements on ';', ignoring ';' inside
// quotes or comments (-- line and /* block */).
// True if a statement (ignoring leading comments/space) begins a PL/SQL block,
// whose internal ';' must NOT split it - it ends only at a '/' line.
static bool stmtIsPlsql(const std::string &s)
{
    size_t i = 0, n = s.size();
    auto skipWs = [&]() {
        for (;;) {
            while (i < n && isspace((unsigned char)s[i])) i++;
            if (i + 1 < n && s[i] == '-' && s[i + 1] == '-') {
                while (i < n && s[i] != '\n') i++; continue;
            }
            if (i + 1 < n && s[i] == '/' && s[i + 1] == '*') {
                i += 2; while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++;
                i += 2; continue;
            }
            break;
        }
    };
    auto word = [&]() {
        std::string w;
        while (i < n && (isalnum((unsigned char)s[i]) || s[i] == '_'))
            w += (char)toupper((unsigned char)s[i++]);
        return w;
    };
    skipWs(); std::string w1 = word();
    if (w1 == "DECLARE" || w1 == "BEGIN") return true;
    if (w1 == "CREATE") {
        skipWs(); std::string w2 = word();
        if (w2 == "OR") { skipWs(); word(); skipWs(); w2 = word(); }  // OR REPLACE
        if (w2 == "PROCEDURE" || w2 == "FUNCTION" || w2 == "PACKAGE" ||
            w2 == "TRIGGER"   || w2 == "TYPE")
            return true;
    }
    return false;
}

static std::vector<std::string> splitStatements(const std::string &text)
{
    std::vector<std::string> out;
    std::string cur;
    bool inSq = false, inDq = false, inLine = false, inBlock = false;
    bool atLineStart = true;
    size_t i = 0, n = text.size();

    auto flush = [&]() {
        size_t a = cur.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) { cur.clear(); return; }
        size_t b = cur.find_last_not_of(" \t\r\n");
        out.push_back(cur.substr(a, b - a + 1));
        cur.clear();
    };

    while (i < n) {
        char c = text[i];
        char nx = (i + 1 < n) ? text[i + 1] : '\0';

        // A line containing only '/' terminates the current buffer (SQL*Plus).
        if (atLineStart && !inSq && !inDq && !inLine && !inBlock) {
            size_t j = i;
            while (j < n && (text[j] == ' ' || text[j] == '\t')) j++;
            if (j < n && text[j] == '/') {
                size_t k = j + 1;
                while (k < n && (text[k] == ' ' || text[k] == '\t')) k++;
                if (k >= n || text[k] == '\n' || text[k] == '\r') {
                    flush();
                    i = k; while (i < n && text[i] != '\n') i++; if (i < n) i++;
                    atLineStart = true;
                    continue;
                }
            }
        }
        atLineStart = false;

        if (inLine)  { cur += c; if (c == '\n') { inLine = false; atLineStart = true; } i++; continue; }
        if (inBlock) { cur += c; if (c == '*' && nx == '/') { cur += '/'; i += 2; inBlock = false; continue; } i++; continue; }
        if (!inSq && !inDq && c == '-' && nx == '-') { inLine = true; cur += c; i++; continue; }
        if (!inSq && !inDq && c == '/' && nx == '*') { inBlock = true; cur += c; i++; continue; }
        if (c == '\'' && !inDq) { inSq = !inSq; cur += c; i++; continue; }
        if (c == '"'  && !inSq) { inDq = !inDq; cur += c; i++; continue; }
        if (c == '\n') { cur += c; atLineStart = true; i++; continue; }
        if (c == ';' && !inSq && !inDq) {
            if (stmtIsPlsql(cur)) { cur += c; i++; continue; }  // keep ';' inside block
            flush();                                            // end normal statement
            i++; continue;
        }
        cur += c; i++;
    }
    flush();
    return out;
}

// True if a statement is only whitespace/comments (nothing to execute).
static bool isBlankSql(const std::string &s)
{
    bool inLine = false, inBlock = false;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        char n = (i + 1 < s.size()) ? s[i + 1] : '\0';
        if (inLine)  { if (c == '\n') inLine = false; continue; }
        if (inBlock) { if (c == '*' && n == '/') { ++i; inBlock = false; } continue; }
        if (c == '-' && n == '-') { inLine = true; ++i; continue; }
        if (c == '/' && n == '*') { inBlock = true; ++i; continue; }
        if (!std::isspace((unsigned char)c)) return false;
    }
    return true;
}

// Run one or more statements in sequence. Continues past errors (so DROPs
// that fail are fine). Shows the last SELECT's result; reports counts.
// Append text to the DBMS_OUTPUT pane and scroll to the end.
static void appendOutput(const std::string &text)
{
    if (!g_hOutput || text.empty()) return;
    std::string t = text;
    std::string crlf;                       // EDIT control wants \r\n
    for (char c : t) { if (c == '\n') crlf += "\r\n"; else if (c != '\r') crlf += c; }
    int len = GetWindowTextLengthA(g_hOutput);
    SendMessageA(g_hOutput, EM_SETSEL, len, len);
    SendMessageA(g_hOutput, EM_REPLACESEL, FALSE, (LPARAM)crlf.c_str());
}

// Turn on server-side DBMS_OUTPUT for the current session.
static void enableDbmsOutput()
{
    if (g_db.isConnected())
        g_db.execute("BEGIN DBMS_OUTPUT.ENABLE(NULL); END;");
}

// ---- Reliable per-row ROWID via an explicit pseudo-column -----------------
// OCI's statement-level OCI_ATTR_ROWID proved unreliable on the deployed
// Instant Client (it came back empty, so in-place UPDATE could never identify
// a row). Instead, for a simple single-table SELECT we append the ROWID
// pseudo-column to the select list, fetch it as ordinary text through the
// proven fast path, then lift it out of the result into QueryResult::rowids so
// the grid never shows it. ROWID is only valid for a single base table anyway,
// which is exactly the case where in-place editing is allowed.
static std::string toUpper2(const std::string &s);              // fwd
static std::vector<std::string> collectTables(const std::string &up);  // fwd
static bool isIdentChar(char c);                                // fwd

static const char *kRowidAlias = "DP_ROWID_";

static bool containsWord(const std::string &up, const char *word)
{
    std::string w = word;
    size_t pos = up.find(w);
    while (pos != std::string::npos) {
        bool lb = (pos == 0) || !isIdentChar(up[pos - 1]);
        bool rb = (pos + w.size() >= up.size()) || !isIdentChar(up[pos + w.size()]);
        if (lb && rb) return true;
        pos = up.find(w, pos + 1);
    }
    return false;
}

// True only for a plain single-table SELECT where ROWID is meaningful.
static bool isSimpleSelectForRowid(const std::string &up, std::string &table)
{
    size_t a = 0; while (a < up.size() && isspace((unsigned char)up[a])) a++;
    if (up.compare(a, 6, "SELECT") != 0) return false;
    if (containsWord(up, "DISTINCT") || containsWord(up, "GROUP")  ||
        containsWord(up, "UNION")    || containsWord(up, "MINUS")  ||
        containsWord(up, "INTERSECT")|| containsWord(up, "JOIN"))   return false;
    std::vector<std::string> tabs = collectTables(up);
    if (tabs.size() != 1) return false;
    table = tabs[0];
    return !table.empty();
}

// Insert ", ROWID DP_ROWID_" just before the top-level FROM. Returns the SQL
// unchanged (caller then skips augmentation) if anything looks unsafe.
static std::string augmentSelectWithRowid(const std::string &sql, const std::string &table)
{
    std::string up = toUpper2(sql);   // 1:1 char map, so offsets match sql
    size_t selStart = 0;
    while (selStart < up.size() && isspace((unsigned char)up[selStart])) selStart++;
    selStart += 6;                                   // past "SELECT"
    size_t fromPos = std::string::npos;
    for (size_t i = selStart; i + 4 <= up.size(); ++i) {
        if (up[i] == '(') return sql;                // subquery/func in list: bail
        if (up.compare(i, 4, "FROM") == 0) {
            bool lb = (i == 0) || !isIdentChar(up[i - 1]);
            bool rb = (i + 4 >= up.size()) || !isIdentChar(up[i + 4]);
            if (lb && rb) { fromPos = i; break; }
        }
    }
    if (fromPos == std::string::npos || fromPos <= selStart) return sql;

    std::string list = sql.substr(selStart, fromPos - selStart);
    std::string t = list;                            // trimmed copy
    size_t b = t.find_first_not_of(" \t\r\n");
    size_t e = t.find_last_not_of(" \t\r\n");
    std::string listTrim = (b == std::string::npos) ? "" : t.substr(b, e - b + 1);

    std::string newList = (listTrim == "*") ? (table + ".*") : list;
    return "SELECT " + newList + ", ROWID " + kRowidAlias + " " + sql.substr(fromPos);
}

// Move the trailing DP_ROWID_ column out of the visible result into rowids.
static void extractRowidColumn(QueryResult &r)
{
    int idx = -1;
    for (size_t i = 0; i < r.columns.size(); ++i)
        if (toUpper2(r.columns[i]) == kRowidAlias) { idx = (int)i; break; }
    if (idx < 0) return;

    r.rowids.assign(r.rows.size(), "");
    for (size_t row = 0; row < r.rows.size(); ++row)
        if (idx < (int)r.rows[row].size()) r.rowids[row] = r.rows[row][idx];

    r.columns.erase(r.columns.begin() + idx);
    if (idx < (int)r.colKind.size()) r.colKind.erase(r.colKind.begin() + idx);
    for (auto &row : r.rows)
        if (idx < (int)row.size()) row.erase(row.begin() + idx);
    // blobCells keys reference earlier (smaller) column indices only, and the
    // rowid column is last and never a BLOB, so those keys remain valid.
}

// Run one statement, transparently adding ROWID for simple single-table selects.
static QueryResult executeWithRowid(const std::string &sql)
{
    std::string up = toUpper2(sql);
    std::string table;
    if (isSimpleSelectForRowid(up, table)) {
        std::string aug = augmentSelectWithRowid(sql, table);
        if (aug != sql) {
            QueryResult r = g_db.execute(aug, g_prefs.maxRows);
            if (r.ok) { extractRowidColumn(r); return r; }
            // Augmented SQL failed (our rewrite was unsafe for this query):
            // fall back to the original so behavior never degrades.
        }
    }
    return g_db.execute(sql, g_prefs.maxRows);
}

// Re-run ONLY the SELECT that produced the current grid (never the whole editor,
// which could re-execute INSERTs). Used to refresh after an in-place LOB update
// so reopening a cell shows the new database value instead of cached bytes.
static void refreshLastResult()
{
    if (!g_db.isConnected() || g_lastResultSql.empty()) return;
    QueryResult r = executeWithRowid(g_lastResultSql);
    if (!r.ok) { setStatus(("Refresh failed: " + r.message).c_str()); return; }
    g_lastResult = r;
    if (g_activeTab >= 0 && g_activeTab < (int)g_tabs.size())
        g_tabs[g_activeTab]->lastResult = r;
    showResult(r);
    setStatus("Refreshed from database.");
}

// Map a few common MIME types to a file extension (best-effort).
static std::string mimeToExt(const std::string &mime)
{
    std::string m = toUpper2(mime);
    if (m.find("PNG")  != std::string::npos) return ".png";
    if (m.find("JPEG") != std::string::npos || m.find("JPG") != std::string::npos) return ".jpg";
    if (m.find("GIF")  != std::string::npos) return ".gif";
    if (m.find("BMP")  != std::string::npos) return ".bmp";
    if (m.find("WEBP") != std::string::npos) return ".webp";
    if (m.find("TIFF") != std::string::npos) return ".tif";
    if (m.find("SVG")  != std::string::npos) return ".svg";
    if (m.find("PDF")  != std::string::npos) return ".pdf";
    if (m.find("ZIP")  != std::string::npos) return ".zip";
    if (m.find("MP4")  != std::string::npos) return ".mp4";
    if (m.find("JSON") != std::string::npos) return ".json";
    if (m.find("XML")  != std::string::npos) return ".xml";
    if (m.find("CSV")  != std::string::npos) return ".csv";
    if (m.find("PLAIN")!= std::string::npos || m.find("TEXT") != std::string::npos) return ".txt";
    return "";
}

// Strip path separators and characters Windows disallows in a filename.
static std::string sanitizeFileName(const std::string &in)
{
    std::string out;
    for (char c : in) {
        if (c=='/'||c=='\\'||c==':'||c=='*'||c=='?'||c=='"'||c=='<'||c=='>'||c=='|'
            || (unsigned char)c < 32) continue;
        out += c;
    }
    size_t b = out.find_first_not_of(" .");
    size_t e = out.find_last_not_of(" .");
    if (b == std::string::npos) return "";
    return out.substr(b, e - b + 1);
}

// Build a sensible download name for the BLOB in result row `row`: prefer a
// FILE_NAME column; else blob_<row>.<ext from MIME_TYPE>; else blob_value.bin.
static std::string suggestedBlobName(int row)
{
    if (row < 0 || row >= (int)g_lastResult.rows.size()) return "blob_value.bin";
    const auto &cols = g_lastResult.columns;
    int fileCol = -1, mimeCol = -1;
    for (size_t i = 0; i < cols.size(); ++i) {
        std::string u = toUpper2(cols[i]);
        if (fileCol < 0 && (u=="FILE_NAME"||u=="FILENAME"||u=="NAME"||u=="FNAME"))
            fileCol = (int)i;
        if (mimeCol < 0 && (u=="MIME_TYPE"||u=="MIMETYPE"||u=="CONTENT_TYPE"))
            mimeCol = (int)i;
    }
    const auto &r = g_lastResult.rows[row];
    if (fileCol >= 0 && fileCol < (int)r.size() && r[fileCol] != "(null)") {
        std::string nm = sanitizeFileName(r[fileCol]);
        if (!nm.empty()) return nm;
    }
    std::string ext;
    if (mimeCol >= 0 && mimeCol < (int)r.size() && r[mimeCol] != "(null)")
        ext = mimeToExt(r[mimeCol]);
    if (ext.empty()) return "blob_value.bin";
    return "blob_" + std::to_string(row + 1) + ext;
}

static void runScript(const std::string &text)
{
    if (!g_db.isConnected()) { setStatus("Connect first."); return; }
    clearDirtyHighlights();          // running anything clears stale edit highlights

    std::vector<std::string> stmts = splitStatements(text);
    int okCount = 0, failCount = 0;
    bool haveSelect = false;
    QueryResult lastSelect;
    std::string lastSelectSql;
    std::string firstError;
    std::vector<std::string> errs;          // per-statement errors for the Messages pane
    int stmtIdx = 0;

    SetCursor(LoadCursor(nullptr, IDC_WAIT));
    for (const std::string &s : stmts) {
        if (isBlankSql(s)) continue;
        ++stmtIdx;
        if (g_history.size() > 500) g_history.erase(g_history.begin());  // cap
        g_history.push_back(s);
        QueryResult r = executeWithRowid(s);
        if (r.ok) {
            ++okCount;
            if (r.isSelect) { lastSelect = r; lastSelectSql = s; haveSelect = true; }
        } else {
            ++failCount;
            if (firstError.empty()) firstError = r.message;
            errs.push_back("[stmt " + std::to_string(stmtIdx) + "] " + r.message);
        }
    }
    SetCursor(LoadCursor(nullptr, IDC_ARROW));

    if (haveSelect) {
        g_lastResult = lastSelect;
        g_lastResultSql = lastSelectSql;
        if (g_activeTab >= 0 && g_activeTab < (int)g_tabs.size())
            g_tabs[g_activeTab]->lastResult = lastSelect;
        showResult(lastSelect);
    }
    if (g_prefs.captureOutput) {              // drain DBMS_OUTPUT into the pane
        std::string o = g_db.fetchDbmsOutput();
        if (!o.empty()) appendOutput(o);
    }

    std::string msg = std::to_string(okCount) + " statement(s) ok";
    if (failCount) msg += ", " + std::to_string(failCount) + " failed";
    if (haveSelect)
        msg += ".  Fetched " + std::to_string(lastSelect.rows.size()) + " row(s)";
    if (!firstError.empty()) msg += ".  First error: " + firstError;
    else msg += ".";
    setStatus(msg.c_str());

    // Mirror execution feedback into the bottom Messages pane (a running log),
    // and auto-show it if a statement failed so the error is visible there.
    {
        SYSTEMTIME st; GetLocalTime(&st);
        char ts[16]; wsprintfA(ts, "%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);
        std::string pane = std::string(ts) + "  " + msg;
        for (auto &e : errs) pane += "\n    ERROR " + e;
        appendOutput(pane);
        if (failCount && !g_prefs.captureOutput && g_hMain) {
            g_prefs.captureOutput = true;                 // reveal the pane on error
            syncMessagesPane();                           // honor float-vs-dock when revealing
        }
    }
}

// Returns the text to run:
//   - if the user has selected (highlighted) text, run exactly that;
//   - otherwise, run the single statement the caret sits in, where
//     statements in the editor are separated by ';'.
static std::string currentStatement()
{
    int len = GetWindowTextLengthA(g_hEdit);
    std::vector<char> buf(len + 1, '\0');
    GetWindowTextA(g_hEdit, buf.data(), len + 1);
    std::string text(buf.data());

    // Is there a selection? EM_GETSEL gives the highlighted range.
    DWORD selStart = 0, selEnd = 0;
    SendMessageA(g_hEdit, EM_GETSEL, (WPARAM)&selStart, (LPARAM)&selEnd);
    size_t bStart = ctrlToByte(text, selStart);     // control -> byte offsets
    size_t bEnd   = ctrlToByte(text, selEnd);
    if (selEnd > selStart)
        return text.substr(bStart, bEnd - bStart);

    // No selection: take the statement around the caret (split on ';').
    int caret = (int)bStart;
    if (caret < 0) caret = 0;
    if (caret > (int)text.size()) caret = (int)text.size();

    size_t start = text.rfind(';', caret > 0 ? caret - 1 : 0);
    start = (start == std::string::npos) ? 0 : start + 1;

    size_t end = text.find(';', caret);
    if (end == std::string::npos) end = text.size();

    return text.substr(start, end - start);
}

// The block of non-blank lines around the caret (used when ';' mode is off).
static std::string currentParagraph()
{
    std::string all = editorText();
    DWORD a = 0, b = 0;
    SendMessageA(g_hEdit, EM_GETSEL, (WPARAM)&a, (LPARAM)&b);
    int caret = (int)ctrlToByte(all, a);            // control -> byte offset
    if (caret < 0) caret = 0;
    if (caret > (int)all.size()) caret = (int)all.size();

    // find start: back up to the first line after a genuinely BLANK line (or text
    // start). A normal CRLF line break ends in '\n' preceded by '\r', so we must
    // not treat a single line break as a boundary - only a truly empty line counts.
    int s = caret;
    while (s > 0) {
        if (all[s-1] == '\n') {                 // we're at the start of a line
            int p = s - 2;
            if (p >= 0 && all[p] == '\r') --p;  // step over this break's '\r'
            if (p < 0 || all[p] == '\n') break; // previous line was blank -> boundary
        }
        --s;
    }
    // find end: forward to a blank line or text end
    int e = caret;
    int n = (int)all.size();
    while (e < n) {
        if (all[e] == '\n' && e + 1 < n && (all[e+1] == '\n' || all[e+1] == '\r')) break;
        ++e;
    }
    if (s < 0) s = 0;
    if (e > n) e = n;
    return all.substr(s, e - s);
}

static void doExecute()
{
    if (!g_db.isConnected()) { setStatus("Connect first."); return; }

    DWORD selStart = 0, selEnd = 0;
    SendMessageA(g_hEdit, EM_GETSEL, (WPARAM)&selStart, (LPARAM)&selEnd);
    std::string text;
    if (selEnd > selStart) {
        std::string all = editorText();
        text = all.substr(ctrlToByte(all, selStart),
                          ctrlToByte(all, selEnd) - ctrlToByte(all, selStart));   // run selection
    } else if (g_prefs.semicolonSep)
        text = currentStatement();    // statement at caret (split on ';')
    else
        text = currentParagraph();    // ';' off -> the block around the caret
    runScript(text);
}

// Ctrl+Enter: run the current line - but if that line is only a fragment of a
// multi-line statement (e.g. the caret sits on a lone "FROM ..." line), run the
// whole statement instead so we never send a broken piece to the database.
static void doExecuteLine()
{
    if (!g_db.isConnected()) { setStatus("Connect first."); return; }
    std::string stmt = g_prefs.semicolonSep ? currentStatement() : currentParagraph();
    if (stmt.find('\n') != std::string::npos || stmt.find('\r') != std::string::npos)
        runScript(stmt);                 // multi-line statement -> run it whole
    else
        runScript(currentLineText());    // genuinely single-line -> just this line
}

// F8 / Execute as Script: run the entire tab.
static void doRunWholeTab()
{
    if (!g_db.isConnected()) { setStatus("Connect first."); return; }
    runScript(editorText());
}

enum { CASE_UPPER = 0, CASE_LOWER, CASE_INIT };

// Convert the selected text (or current line if no selection) to a case.
static void convertCase(int mode)
{
    DWORD a = 0, b = 0;
    SendMessageA(g_hEdit, EM_GETSEL, (WPARAM)&a, (LPARAM)&b);
    if (a == b) {                                  // no selection -> current line
        int line  = (int)SendMessageA(g_hEdit, EM_EXLINEFROMCHAR, 0, (LPARAM)a);
        int start = (int)SendMessageA(g_hEdit, EM_LINEINDEX, line, 0);
        int len   = (int)SendMessageA(g_hEdit, EM_LINELENGTH, start, 0);
        a = start; b = start + len;
        SendMessageA(g_hEdit, EM_SETSEL, a, b);
    }
    if (a == b) return;

    // Pull the selected characters straight from the control. EM_GETSELTEXT works
    // in the control's own coordinates, so this is immune to the CRLF/position
    // mismatch that previously corrupted multi-line edits.
    std::vector<char> sbuf((size_t)(b - a) * 2 + 2, 0);
    SendMessageA(g_hEdit, EM_GETSELTEXT, 0, (LPARAM)sbuf.data());
    std::string seg(sbuf.data());

    bool newWord = true;
    for (char &c : seg) {
        if (mode == CASE_UPPER)      c = (char)toupper((unsigned char)c);
        else if (mode == CASE_LOWER) c = (char)tolower((unsigned char)c);
        else {                       // InitCap
            if (isalnum((unsigned char)c)) {
                c = newWord ? (char)toupper((unsigned char)c)
                            : (char)tolower((unsigned char)c);
                newWord = false;
            } else newWord = true;
        }
    }
    g_suppressChange = true;
    SendMessageA(g_hEdit, EM_REPLACESEL, TRUE, (LPARAM)seg.c_str());
    g_suppressChange = false;
    SendMessageA(g_hEdit, EM_SETSEL, a, b);   // re-select (length unchanged by case)
    markDirty();
    // Re-highlight, but DON'T auto-uppercase here: the user just asked for a
    // specific case, so keyword auto-upper must not immediately revert it.
    bool savedUpper = g_prefs.autoUpper; g_prefs.autoUpper = false;
    if (g_prefs.highlight) applySyntax(g_hEdit);
    g_prefs.autoUpper = savedUpper;
}

// Ctrl+Shift+C: cycle the selection's case UPPER -> lower -> InitCap -> ...
static void cycleCase()
{
    static int s_caseStep = 0;            // remembers position in the cycle
    int mode = s_caseStep % 3;            // 0=UPPER, 1=lower, 2=InitCap
    s_caseStep = (s_caseStep + 1) % 3;
    convertCase(mode);
}

// Format the current editor content (pretty-print) and re-highlight.
static fmt::Lang g_fmtLang = fmt::Lang::Sql;   // language used by Format (remembers last choice)

// Replace the entire editor contents as ONE undoable step. SetWindowText wipes
// the undo history, so use select-all + EM_REPLACESEL instead (Ctrl+Z then works).
static void replaceEditorTextUndoable(const std::string &text)
{
    if (!g_hEdit) return;
    std::string crlf = toCrlf(text);
    SendMessageA(g_hEdit, WM_SETREDRAW, FALSE, 0);
    SendMessageA(g_hEdit, EM_SETSEL, 0, -1);
    SendMessageA(g_hEdit, EM_REPLACESEL, TRUE, (LPARAM)crlf.c_str());
    SendMessageA(g_hEdit, EM_SETSEL, 0, 0);
    SendMessageA(g_hEdit, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(g_hEdit, nullptr, TRUE);
}

static void doFormatAs(fmt::Lang lang)
{
    g_fmtLang = lang;
    std::string t = editorText();
    bool sqlish = (lang == fmt::Lang::Sql || lang == fmt::Lang::PlSql);
    std::string issue = sqlish ? sqlStructuralIssue(t) : std::string();
    std::string f = fmt::formatCode(t, lang);
    g_suppressChange = true;
    replaceEditorTextUndoable(f);                 // keep undo history (Ctrl+Z reverts the format)
    g_suppressChange = false;
    if (g_activeTab >= 0) { g_tabs[g_activeTab]->dirty = true; updateTabLabel(g_activeTab); }
    if (sqlish) applySyntax(g_hEdit);            // keyword colouring is SQL-specific
    if (g_prefs.charCount) updateCharCount();
    if (!issue.empty()) {
        setStatus(("Formatted, but check: " + issue).c_str());
        MessageBoxA(g_hMain, ("The script was formatted, but it looks structurally incomplete:\n\n  "
                    + issue + "\n\nOracle will report the exact error on execute; "
                    "use Query > Explain Plan to parse without running.").c_str(),
                    "Format - possible issue", MB_OK | MB_ICONWARNING);
    } else {
        setStatus((std::string("Formatted as ") + fmt::langName(lang) + ".").c_str());
    }
}

static void doFormat() { doFormatAs(g_fmtLang); }   // toolbar / menu / right-click "Format"

// Show the execution plan for the current statement.
static void doExplainPlan(HWND hwnd)
{
    if (!g_db.isConnected()) { setStatus("Connect first."); return; }
    std::string stmt = g_prefs.semicolonSep ? currentStatement() : currentLineText();
    // strip trailing ';'
    while (!stmt.empty() && (stmt.back() == ';' || isspace((unsigned char)stmt.back())))
        stmt.pop_back();
    if (stmt.empty()) { setStatus("No statement to explain."); return; }

    QueryResult e = g_db.execute("EXPLAIN PLAN FOR " + stmt);
    if (!e.ok) { showTextViewer(hwnd, "Explain Plan - error", e.message); return; }

    QueryResult p = g_db.execute(
        "SELECT plan_table_output FROM TABLE(DBMS_XPLAN.DISPLAY())");
    if (!p.ok) { showTextViewer(hwnd, "Explain Plan - error", p.message); return; }

    std::string out;
    for (auto &row : p.rows) { if (!row.empty()) out += row[0]; out += "\r\n"; }
    showTextViewer(hwnd, "Execution Plan", out);
}

// Run the entire editor as a script (every statement).
static void doRunScript()
{
    runScript(editorText());
}

// Query each category once and cache the object names.
// Query object names of a type from the data dictionary, filtered by a LIKE
// pattern (server-side). Empty pattern returns nothing (lazy: we don't bulk-load).
static std::string upperStr(const std::string &);   // fwd (defined later)

static std::vector<std::string> queryObjectNames(const std::string &type,
                                                 const std::string &likePat)
{
    std::string col, from, extra;
    if      (type == "TABLE")    { col = "table_name";    from = "user_tables"; }
    else if (type == "VIEW")     { col = "view_name";     from = "user_views"; }
    else if (type == "SEQUENCE") { col = "sequence_name"; from = "user_sequences"; }
    else if (type == "TRIGGER")  { col = "trigger_name";  from = "user_triggers"; }
    else { col = "object_name"; from = "user_objects"; extra = " AND object_type='" + type + "'"; }

    std::string pat;                                 // escape single quotes
    for (char c : likePat) { pat += c; if (c == '\'') pat += '\''; }
    std::string sql = "SELECT " + col + " FROM " + from +
                      " WHERE " + col + " LIKE '" + pat + "'" + extra +
                      " ORDER BY " + col;
    std::vector<std::string> out;
    QueryResult r = g_db.execute(sql);
    for (auto &row : r.rows) if (!row.empty()) out.push_back(row[0]);
    return out;
}

// Turn typed text into an Oracle LIKE pattern: uppercased; if it has no
// wildcard, wrap as %TEXT% so a bare word matches anywhere.
static std::string toLikePattern(const std::string &text)
{
    std::string p = upperStr(text);
    if (p.find('%') == std::string::npos && p.find('_') == std::string::npos)
        p = "%" + p + "%";
    return p;
}

// Render the tree from g_objCache (already server-filtered). Expand non-empty
// categories when the user is actively filtering.
static void loadTree(bool expand)
{
    TreeView_DeleteAllItems(g_hTree);
    for (size_t i = 0; i < (sizeof(kCategories) / sizeof(kCategories[0])); ++i) {
        TVINSERTSTRUCTA tis; ZeroMemory(&tis, sizeof(tis));
        tis.hParent = TVI_ROOT;
        tis.hInsertAfter = TVI_LAST;
        tis.item.mask = TVIF_TEXT | TVIF_IMAGE | TVIF_SELECTEDIMAGE;
        tis.item.pszText = (LPSTR)kCategories[i][0];
        tis.item.iImage = tis.item.iSelectedImage = (int)i;
        HTREEITEM hCat = TreeView_InsertItem(g_hTree, &tis);

        if (i < g_objCache.size()) {
            for (auto &n : g_objCache[i]) {
                TVINSERTSTRUCTA ci; ZeroMemory(&ci, sizeof(ci));
                ci.hParent = hCat;
                ci.hInsertAfter = TVI_LAST;
                ci.item.mask = TVIF_TEXT | TVIF_IMAGE | TVIF_SELECTEDIMAGE;
                ci.item.pszText = (LPSTR)n.c_str();
                ci.item.iImage = ci.item.iSelectedImage = (int)i;
                TreeView_InsertItem(g_hTree, &ci);
            }
            if (expand && !g_objCache[i].empty())
                TreeView_Expand(g_hTree, hCat, TVE_EXPAND);
        }
    }
}

// Fetch objects matching the filter (server-side) and rebuild the tree.
// Empty filter -> show categories only, fetch nothing (lazy).
static void refreshTree(const std::string &filterText)
{
    g_objCache.assign(sizeof(kCategories) / sizeof(kCategories[0]), {});
    std::string raw = filterText;
    size_t a = raw.find_first_not_of(" \t");
    raw = (a == std::string::npos) ? "" : raw.substr(a);

    int typeSel = g_hFilterType ? (int)SendMessageA(g_hFilterType, CB_GETCURSEL, 0, 0) : 0;
    bool oneType = (typeSel > 0);     // 0 = "All types"; otherwise category typeSel-1

    if (!g_db.isConnected()) { loadTree(false); return; }
    // Lazy only when no type is chosen AND no filter text. Choosing a type lists
    // all of that type; this is the per-type search (no filtering across all types).
    if (raw.empty() && !oneType) { loadTree(false); return; }

    std::string pat = raw.empty() ? "%" : toLikePattern(raw);
    for (size_t i = 0; i < (sizeof(kCategories) / sizeof(kCategories[0])); ++i) {
        if (oneType && (int)i != typeSel - 1) continue;     // restrict to the chosen type
        g_objCache[i] = queryObjectNames(kCategories[i][1], pat);
    }
    loadTree(true);
}

static void onTreeDblClk()
{
    HTREEITEM h = TreeView_GetSelection(g_hTree);
    if (!h) return;

    char text[256] = {0};
    TVITEMA it; ZeroMemory(&it, sizeof(it));
    it.mask = TVIF_TEXT | TVIF_HANDLE;
    it.hItem = h; it.pszText = text; it.cchTextMax = sizeof(text);
    TreeView_GetItem(g_hTree, &it);

    HTREEITEM hp = TreeView_GetParent(g_hTree, h);
    if (!hp) return;   // a category node, not an object

    char ptext[256] = {0};
    TVITEMA pit; ZeroMemory(&pit, sizeof(pit));
    pit.mask = TVIF_TEXT | TVIF_HANDLE;
    pit.hItem = hp; pit.pszText = ptext; pit.cchTextMax = sizeof(ptext);
    TreeView_GetItem(g_hTree, &pit);

    if (strcmp(ptext, "Tables") == 0 || strcmp(ptext, "Views") == 0) {
        std::string sql = std::string("SELECT * FROM ") + text + ";";
        std::string cur = editorText();              // open in a new tab unless the
        bool blank = cur.find_first_not_of(" \t\r\n") == std::string::npos;
        if (!blank) addTab();                        // current tab is empty
        SetWindowTextA(g_hEdit, sql.c_str());
        doExecute();
    }
}

// Quote a CSV field if it contains a comma, quote, or newline.
static std::string csvField(const std::string &s)
{
    if (s.find_first_of(",\"\r\n") == std::string::npos) return s;
    std::string o = "\"";
    for (char c : s) { if (c == '"') o += "\"\""; else o += c; }
    o += "\"";
    return o;
}

// Export the full in-memory result set to a CSV file the user chooses.
static void exportCsv(HWND hwnd)
{
    if (g_lastResult.columns.empty()) { setStatus("No results to export."); return; }

    char path[MAX_PATH] = "results.csv";
    OPENFILENAMEA ofn; ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = hwnd;
    ofn.lpstrFilter = "CSV files\0*.csv\0All files\0*.*\0";
    ofn.lpstrFile   = path;
    ofn.nMaxFile    = MAX_PATH;
    ofn.lpstrDefExt = "csv";
    ofn.Flags       = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!GetSaveFileNameA(&ofn)) return;

    FILE *f = fopen(path, "wb");
    if (!f) { setStatus("Could not open file for writing."); return; }

    for (size_t i = 0; i < g_lastResult.columns.size(); ++i) {
        if (i) fputc(',', f);
        std::string fld = csvField(g_lastResult.columns[i]);
        fwrite(fld.data(), 1, fld.size(), f);
    }
    fputs("\r\n", f);
    for (const auto &row : g_lastResult.rows) {
        for (size_t i = 0; i < row.size(); ++i) {
            if (i) fputc(',', f);
            std::string fld = csvField(row[i]);
            fwrite(fld.data(), 1, fld.size(), f);
        }
        fputs("\r\n", f);
    }
    fclose(f);
    setStatus(("Exported " + std::to_string(g_lastResult.rows.size()) +
               " row(s) to " + path).c_str());
}

// True for errors that mean "a fresh session can't see this object" - typically an
// uncommitted table on the main session.
static bool bgNotVisibleError(const std::string &m)
{
    return m.find("ORA-00942") != std::string::npos ||
           m.find("does not exist") != std::string::npos ||
           m.find("ORA-00904") != std::string::npos;   // invalid identifier (uncommitted column)
}

// Worker thread. Reads the job globals (set on the UI thread before spawn, untouched
// during the run). If 'allowRerun', it re-runs the saved SQL UNBOUNDED on its OWN
// connection so the file has ALL rows. If that fails because the object isn't visible
// to a fresh session, it does NOT write - it asks the UI to offer "commit and retry".
static void bgExportWorker(bool allowRerun)
{
    const std::vector<std::string>              *cols = &g_bgCols;   // default: visible grid
    const std::vector<std::vector<std::string>> *rows = &g_bgRows;
    QueryResult rr;
    std::string note;
    std::string path = g_bgFile;

    if (allowRerun && !g_bgSql.empty()) {
        Db db;
        if (db.connect(g_bgConn)) {
            rr = db.execute(g_bgSql, 0);                  // 0 = ALL rows
            db.disconnect();
            if (rr.ok && rr.isSelect && !rr.columns.empty()) { cols = &rr.columns; rows = &rr.rows; }
            else if (bgNotVisibleError(rr.message)) {
                g_bgResultMsg = rr.message;               // UI will prompt to commit & retry
                g_bgRunning.store(false);
                PostMessageA(g_hMain, WM_BGEXPORT_NEEDCOMMIT, 0, 0);
                return;
            } else {
                note = "  (couldn't re-run for all rows: " + rr.message + " - exported the visible grid)";
            }
        } else {
            note = "  (couldn't open a background connection - exported the visible grid)";
        }
    }
    g_bgTotal = (long long)rows->size();

    FILE *f = fopen(path.c_str(), "wb");
    if (!f) {
        g_bgResultMsg = "Background export failed: could not open " + path;
        g_bgRunning.store(false);
        PostMessageA(g_hMain, WM_BGEXPORT_DONE, 0, 0);
        return;
    }
    for (size_t i = 0; i < cols->size(); ++i) {
        if (i) fputc(',', f);
        std::string fld = csvField((*cols)[i]); fwrite(fld.data(), 1, fld.size(), f);
    }
    fputs("\r\n", f);
    long long n = 0; bool cancelled = false;
    for (const auto &row : *rows) {
        if (g_bgCancel.load()) { cancelled = true; break; }
        for (size_t i = 0; i < row.size(); ++i) {
            if (i) fputc(',', f);
            std::string fld = csvField(row[i]); fwrite(fld.data(), 1, fld.size(), f);
        }
        fputs("\r\n", f);
        ++n; g_bgDone.store(n);
    }
    fclose(f);
    g_bgResultMsg = cancelled
        ? ("Background export cancelled after " + std::to_string(n) + " row(s). Partial file: " + path + note)
        : ("Background export finished: " + std::to_string(n) + " row(s) -> " + path + note);
    g_bgRunning.store(false);
    PostMessageA(g_hMain, WM_BGEXPORT_DONE, 0, 0);
}

// Spawn the background worker (UI thread) using the current job globals.
static void bgLaunch(HWND hwnd, bool allowRerun)
{
    g_bgKind = 0;
    g_bgDone.store(0); g_bgCancel.store(false); g_bgResultMsg.clear();
    g_bgRunning.store(true);
    if (g_bgThread.joinable()) g_bgThread.join();
    g_bgThread = std::thread(bgExportWorker, allowRerun);
    SetTimer(hwnd, kBgTimerId, 300, nullptr);
}

// Start a background CSV export of the current grid (ALL rows). Gated by the
// Preferences "Enable background jobs" setting; only one job runs at a time.
static void startBgExportCsv(HWND hwnd)
{
    if (!g_prefs.bgImport) {
        MessageBoxA(hwnd, "Turn on 'Enable background jobs' in Tools > Preferences first.",
                    "Background export", MB_ICONINFORMATION);
        return;
    }
    if (g_bgRunning.load()) {
        MessageBoxA(hwnd, "A background job is already running.\n"
                          "Wait for it to finish, or cancel it (right-click the grid).",
                    "Background export", MB_ICONINFORMATION);
        return;
    }
    if (g_lastResult.columns.empty()) { setStatus("No results to export."); return; }

    char path[MAX_PATH] = "results.csv";
    OPENFILENAMEA ofn; ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn); ofn.hwndOwner = hwnd;
    ofn.lpstrFilter = "CSV files\0*.csv\0All files\0*.*\0";
    ofn.lpstrFile = path; ofn.nMaxFile = MAX_PATH; ofn.lpstrDefExt = "csv";
    if (!g_prefs.workspace.empty()) ofn.lpstrInitialDir = g_prefs.workspace.c_str();  // predictable location
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!GetSaveFileNameA(&ofn)) return;

    // Store the job so the worker (and a possible retry) can use it.
    g_bgConn = g_conn;
    g_bgSql  = g_lastResultSql;
    g_bgCols = g_lastResult.columns;
    g_bgRows = g_lastResult.rows;
    g_bgFile = path;
    g_bgTotal = g_bgSql.empty() ? (long long)g_bgRows.size() : 0;

    bgLaunch(hwnd, true);
    setStatus((g_bgSql.empty()
        ? ("Background export started -> " + std::string(path))
        : ("Background export started (all rows) -> " + std::string(path))).c_str());
}

// Escape helpers for the other formats.
static std::string xmlEsc(const std::string &s)
{
    std::string o;
    for (char c : s) {
        switch (c) {
            case '&': o += "&amp;";  break;
            case '<': o += "&lt;";   break;
            case '>': o += "&gt;";   break;
            case '"': o += "&quot;"; break;
            case '\'':o += "&apos;"; break;
            default:  o += c;
        }
    }
    return o;
}
static std::string jsonEsc(const std::string &s)
{
    std::string o;
    for (char c : s) {
        switch (c) {
            case '"':  o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n";  break;
            case '\r': o += "\\r";  break;
            case '\t': o += "\\t";  break;
            default:   o += c;
        }
    }
    return o;
}

// Make a safe XML tag from a column name (spreadsheet apps and JSON are lenient; XML is not).
static std::string xmlTag(const std::string &s)
{
    std::string o;
    for (char c : s)
        o += (isalnum((unsigned char)c) || c == '_') ? c : '_';
    if (o.empty() || isdigit((unsigned char)o[0])) o = "_" + o;
    return o;
}

// Common save-file dialog; returns false if cancelled.
static bool askSavePath(HWND hwnd, const char *filter, const char *defExt,
                        const char *defName, std::string &out)
{
    char path[MAX_PATH];
    lstrcpynA(path, defName, MAX_PATH);
    OPENFILENAMEA ofn; ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = hwnd;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile   = path;
    ofn.nMaxFile    = MAX_PATH;
    ofn.lpstrDefExt = defExt;
    ofn.Flags       = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!GetSaveFileNameA(&ofn)) return false;
    out = path;
    return true;
}

// ---- Native .xlsx export --------------------------------------------------
// Writes a real Office Open XML workbook. The .xlsx container is a ZIP; we emit
// it with STORED (uncompressed) entries so no deflate/zlib dependency is needed
// - Spreadsheet apps open stored zips fine. Each entry carries a CRC32 of its bytes.
static unsigned long crc32_xlsx(const unsigned char *p, size_t n)
{
    static unsigned long table[256]; static bool init = false;
    if (!init) {
        for (unsigned long i = 0; i < 256; ++i) {
            unsigned long c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88820UL ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        init = true;
    }
    unsigned long c = 0xFFFFFFFFUL;
    for (size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFUL;
}
static void zput16(std::string &b, unsigned v) { b += (char)(v & 0xFF); b += (char)((v >> 8) & 0xFF); }
static void zput32(std::string &b, unsigned long v) {
    b += (char)(v & 0xFF); b += (char)((v >> 8) & 0xFF);
    b += (char)((v >> 16) & 0xFF); b += (char)((v >> 24) & 0xFF);
}

struct XlsxPart { std::string name, data; };

static bool writeStoredZip(const std::string &path, const std::vector<XlsxPart> &parts)
{
    std::string out, central;
    std::vector<unsigned long> offsets(parts.size()), crcs(parts.size());
    for (size_t i = 0; i < parts.size(); ++i) {
        const auto &p = parts[i];
        crcs[i]    = crc32_xlsx((const unsigned char*)p.data.data(), p.data.size());
        offsets[i] = (unsigned long)out.size();
        zput32(out, 0x04034b50);                 // local file header signature
        zput16(out, 20); zput16(out, 0); zput16(out, 0);     // ver, flags, stored
        zput16(out, 0); zput16(out, 0);                      // mod time/date
        zput32(out, crcs[i]);
        zput32(out, (unsigned long)p.data.size());           // compressed size
        zput32(out, (unsigned long)p.data.size());           // uncompressed size
        zput16(out, (unsigned)p.name.size()); zput16(out, 0);
        out += p.name; out += p.data;
    }
    unsigned long cdStart = (unsigned long)out.size();
    for (size_t i = 0; i < parts.size(); ++i) {
        const auto &p = parts[i];
        zput32(central, 0x02014b50);             // central directory header
        zput16(central, 20); zput16(central, 20); zput16(central, 0); zput16(central, 0);
        zput16(central, 0); zput16(central, 0);
        zput32(central, crcs[i]);
        zput32(central, (unsigned long)p.data.size());
        zput32(central, (unsigned long)p.data.size());
        zput16(central, (unsigned)p.name.size());
        zput16(central, 0); zput16(central, 0); zput16(central, 0); zput16(central, 0);
        zput32(central, 0);
        zput32(central, offsets[i]);
        central += p.name;
    }
    out += central;
    zput32(out, 0x06054b50);                     // end of central directory
    zput16(out, 0); zput16(out, 0);
    zput16(out, (unsigned)parts.size()); zput16(out, (unsigned)parts.size());
    zput32(out, (unsigned long)central.size());
    zput32(out, cdStart);
    zput16(out, 0);

    FILE *f = fopen(path.c_str(), "wb");
    if (!f) return false;
    fwrite(out.data(), 1, out.size(), f);
    fclose(f);
    return true;
}

static std::string xlsxColRef(int col0)          // 0->A, 25->Z, 26->AA
{
    std::string s; int n = col0;
    do { s = char('A' + (n % 26)) + s; n = n / 26 - 1; } while (n >= 0);
    return s;
}

// True if the value should be written as a spreadsheet number. Excludes values
// with leading zeros (e.g. "007") so codes keep their formatting as text.
static bool xlsxNumeric(const std::string &v)
{
    if (v.empty() || !looksNumeric(v)) return false;
    if (v.size() > 1 && v[0] == '0' && v[1] != '.') return false;
    if (v.size() > 2 && (v[0] == '+' || v[0] == '-') && v[1] == '0' && v[2] != '.') return false;
    return true;
}

static void exportXlsx(HWND hwnd)
{
    if (g_lastResult.columns.empty()) { setStatus("No results to export."); return; }
    std::string path;
    if (!askSavePath(hwnd, "Spreadsheet (.xlsx)\0*.xlsx\0All files\0*.*\0", "xlsx", "results.xlsx", path))
        return;

    const auto &cols = g_lastResult.columns;
    const auto &rows = g_lastResult.rows;

    std::string sheet =
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\r\n"
        "<worksheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\"><sheetData>";
    sheet += "<row r=\"1\">";
    for (size_t c = 0; c < cols.size(); ++c)
        sheet += "<c r=\"" + xlsxColRef((int)c) + "1\" t=\"inlineStr\" s=\"1\"><is><t xml:space=\"preserve\">"
               + xmlEsc(cols[c]) + "</t></is></c>";
    sheet += "</row>";
    for (size_t r = 0; r < rows.size(); ++r) {
        const auto &row = rows[r];
        int rn = (int)r + 2;
        sheet += "<row r=\"" + std::to_string(rn) + "\">";
        for (size_t c = 0; c < cols.size(); ++c) {
            std::string val = (c < row.size()) ? row[c] : "";
            std::string ref = xlsxColRef((int)c) + std::to_string(rn);
            if (xlsxNumeric(val))
                sheet += "<c r=\"" + ref + "\"><v>" + val + "</v></c>";
            else
                sheet += "<c r=\"" + ref + "\" t=\"inlineStr\"><is><t xml:space=\"preserve\">"
                       + xmlEsc(val) + "</t></is></c>";
        }
        sheet += "</row>";
    }
    sheet += "</sheetData></worksheet>";

    std::vector<XlsxPart> parts;
    parts.push_back({ "[Content_Types].xml",
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\r\n"
        "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
        "<Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>"
        "<Default Extension=\"xml\" ContentType=\"application/xml\"/>"
        "<Override PartName=\"/xl/workbook.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml\"/>"
        "<Override PartName=\"/xl/worksheets/sheet1.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml\"/>"
        "<Override PartName=\"/xl/styles.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.styles+xml\"/>"
        "</Types>" });
    parts.push_back({ "_rels/.rels",
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\r\n"
        "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
        "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"xl/workbook.xml\"/>"
        "</Relationships>" });
    parts.push_back({ "xl/workbook.xml",
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\r\n"
        "<workbook xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\" "
        "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">"
        "<sheets><sheet name=\"Result\" sheetId=\"1\" r:id=\"rId1\"/></sheets></workbook>" });
    parts.push_back({ "xl/_rels/workbook.xml.rels",
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\r\n"
        "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
        "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" Target=\"worksheets/sheet1.xml\"/>"
        "<Relationship Id=\"rId2\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles\" Target=\"styles.xml\"/>"
        "</Relationships>" });
    parts.push_back({ "xl/styles.xml",
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\r\n"
        "<styleSheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\">"
        "<fonts count=\"2\"><font><sz val=\"11\"/><name val=\"Calibri\"/></font>"
        "<font><b/><sz val=\"11\"/><name val=\"Calibri\"/></font></fonts>"
        "<fills count=\"2\"><fill><patternFill patternType=\"none\"/></fill>"
        "<fill><patternFill patternType=\"gray125\"/></fill></fills>"
        "<borders count=\"1\"><border/></borders>"
        "<cellStyleXfs count=\"1\"><xf numFmtId=\"0\" fontId=\"0\" fillId=\"0\" borderId=\"0\"/></cellStyleXfs>"
        "<cellXfs count=\"2\"><xf numFmtId=\"0\" fontId=\"0\" fillId=\"0\" borderId=\"0\" xfId=\"0\"/>"
        "<xf numFmtId=\"0\" fontId=\"1\" fillId=\"0\" borderId=\"0\" xfId=\"0\" applyFont=\"1\"/></cellXfs>"
        "<cellStyles count=\"1\"><cellStyle name=\"Normal\" xfId=\"0\" builtinId=\"0\"/></cellStyles>"
        "</styleSheet>" });
    parts.push_back({ "xl/worksheets/sheet1.xml", sheet });

    if (writeStoredZip(path, parts))
        setStatus(("Exported " + std::to_string(rows.size()) + " row(s) to " + path).c_str());
    else
        setStatus("Could not write the .xlsx file.");
}

static void exportJson(HWND hwnd)
{
    if (g_lastResult.columns.empty()) { setStatus("No results to export."); return; }
    std::string path;
    if (!askSavePath(hwnd, "JSON files\0*.json\0All files\0*.*\0", "json", "results.json", path))
        return;
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) { setStatus("Could not open file."); return; }
    const auto &R = g_lastResult;
    fputs("[\n", f);
    for (size_t r = 0; r < R.rows.size(); ++r) {
        fputs("  {", f);
        for (size_t c = 0; c < R.columns.size(); ++c) {
            std::string v = (c < R.rows[r].size()) ? R.rows[r][c] : "";
            std::string kv = "\"" + jsonEsc(R.columns[c]) + "\": \"" + jsonEsc(v) + "\"";
            fputs(kv.c_str(), f);
            if (c + 1 < R.columns.size()) fputs(", ", f);
        }
        fputs(r + 1 < R.rows.size() ? "},\n" : "}\n", f);
    }
    fputs("]\n", f);
    fclose(f);
    setStatus(("Exported JSON to " + path).c_str());
}

static void exportXml(HWND hwnd)
{
    if (g_lastResult.columns.empty()) { setStatus("No results to export."); return; }
    std::string path;
    if (!askSavePath(hwnd, "XML files\0*.xml\0All files\0*.*\0", "xml", "results.xml", path))
        return;
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) { setStatus("Could not open file."); return; }
    const auto &R = g_lastResult;
    std::vector<std::string> tags;
    for (auto &c : R.columns) tags.push_back(xmlTag(c));
    fputs("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<rows>\n", f);
    for (const auto &row : R.rows) {
        fputs("  <row>\n", f);
        for (size_t c = 0; c < R.columns.size(); ++c) {
            std::string v = (c < row.size()) ? row[c] : "";
            std::string line = "    <" + tags[c] + ">" + xmlEsc(v) + "</" + tags[c] + ">\n";
            fputs(line.c_str(), f);
        }
        fputs("  </row>\n", f);
    }
    fputs("</rows>\n", f);
    fclose(f);
    setStatus(("Exported XML to " + path).c_str());
}

static void exportHtml(HWND hwnd)
{
    if (g_lastResult.columns.empty()) { setStatus("No results to export."); return; }
    std::string path;
    if (!askSavePath(hwnd, "HTML files\0*.html\0All files\0*.*\0", "html", "results.html", path))
        return;
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) { setStatus("Could not open file."); return; }
    const auto &R = g_lastResult;
    fputs("<!DOCTYPE html>\n<html><head><meta charset=\"utf-8\">\n", f);
    fputs("<style>body{font-family:Segoe UI,Arial,sans-serif;font-size:13px}"
          "table{border-collapse:collapse}"
          "th,td{border:1px solid #ccc;padding:4px 8px}"
          "th{background:#1e6ec8;color:#fff;text-align:left}"
          "tr:nth-child(even){background:#f3f5f8}</style></head>\n<body>\n<table>\n<tr>", f);
    for (auto &col : R.columns) {
        std::string th = "<th>" + xmlEsc(col) + "</th>";
        fputs(th.c_str(), f);
    }
    fputs("</tr>\n", f);
    for (const auto &row : R.rows) {
        fputs("<tr>", f);
        for (size_t c = 0; c < R.columns.size(); ++c) {
            std::string v = (c < row.size()) ? row[c] : "";
            std::string td = "<td>" + xmlEsc(v) + "</td>";
            fputs(td.c_str(), f);
        }
        fputs("</tr>\n", f);
    }
    fputs("</table>\n</body></html>\n", f);
    fclose(f);
    setStatus(("Exported HTML to " + path).c_str());
}

// Spreadsheet export via SpreadsheetML (XML that spreadsheet apps open natively - no ZIP/dependency).
static void exportSpreadsheetXml(HWND hwnd)
{
    if (g_lastResult.columns.empty()) { setStatus("No results to export."); return; }
    std::string path;
    if (!askSavePath(hwnd, "XML Spreadsheet (.xls)\0*.xls\0All files\0*.*\0", "xls", "results.xls", path))
        return;
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) { setStatus("Could not open file."); return; }
    const auto &R = g_lastResult;
    fputs("<?xml version=\"1.0\"?>\n"
          "<?mso-application progid=\"Excel.Sheet\"?>\n"
          "<Workbook xmlns=\"urn:schemas-microsoft-com:office:spreadsheet\"\n"
          " xmlns:ss=\"urn:schemas-microsoft-com:office:spreadsheet\">\n"
          "<Worksheet ss:Name=\"Results\">\n<Table>\n", f);
    fputs("<Row>", f);
    for (auto &col : R.columns) {
        std::string c = "<Cell><Data ss:Type=\"String\">" + xmlEsc(col) + "</Data></Cell>";
        fputs(c.c_str(), f);
    }
    fputs("</Row>\n", f);
    for (const auto &row : R.rows) {
        fputs("<Row>", f);
        for (size_t i = 0; i < R.columns.size(); ++i) {
            std::string v = (i < row.size()) ? row[i] : "";
            const char *type = looksNumeric(v) && !v.empty() ? "Number" : "String";
            std::string c = "<Cell><Data ss:Type=\"" + std::string(type) + "\">"
                          + xmlEsc(v) + "</Data></Cell>";
            fputs(c.c_str(), f);
        }
        fputs("</Row>\n", f);
    }
    fputs("</Table>\n</Worksheet>\n</Workbook>\n", f);
    fclose(f);
    setStatus(("Exported spreadsheet to " + path).c_str());
}

// ---- reusable text viewer (used by DDL extract, later CLOB/XML) --------
static std::string g_viewText;
static std::string g_viewTitle = "Viewer";

static void copyToClipboard(HWND owner, const std::string &text)
{
    if (!OpenClipboard(owner)) return;
    EmptyClipboard();
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, text.size() + 1);
    if (h) {
        void *p = GlobalLock(h);
        if (p) { memcpy(p, text.c_str(), text.size() + 1); GlobalUnlock(h); }
        SetClipboardData(CF_TEXT, h);
    }
    CloseClipboard();
}

static INT_PTR CALLBACK TextViewProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG:
        SetWindowTextA(dlg, g_viewTitle.c_str());
        SendDlgItemMessageA(dlg, IDC_VIEWTEXT, WM_SETFONT, (WPARAM)g_hMono, TRUE);
        SendDlgItemMessageA(dlg, IDC_VIEWTEXT, EM_SETLIMITTEXT, 0x7FFFFFFF, 0);
        SetDlgItemTextA(dlg, IDC_VIEWTEXT, g_viewText.c_str());
        return TRUE;
    case WM_SIZE: {
        RECT rc; GetClientRect(dlg, &rc);
        int btnH = 18, pad = 6;
        MoveWindow(GetDlgItem(dlg, IDC_VIEWTEXT), pad, pad,
                   rc.right - 2 * pad, rc.bottom - btnH - 3 * pad, TRUE);
        int y = rc.bottom - btnH - pad;
        MoveWindow(GetDlgItem(dlg, IDC_COPY), rc.right - 2 * 56 - pad, y, 50, btnH, TRUE);
        MoveWindow(GetDlgItem(dlg, IDOK),     rc.right - 56 - pad,     y, 50, btnH, TRUE);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_COPY) { copyToClipboard(dlg, g_viewText); return TRUE; }
        if (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL) {
            EndDialog(dlg, IDOK); return TRUE;
        }
        break;
    }
    return FALSE;
}

static void showTextViewer(HWND owner, const std::string &title, const std::string &text)
{
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(owner, GWLP_HINSTANCE);
    g_viewTitle = title;
    g_viewText  = toCrlf(text);          // EDIT control needs CRLF for line breaks
    DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_TEXTVIEW), owner, TextViewProc);
}

// Map a browser category label to the DBMS_METADATA object type.
static const char *categoryToMetaType(const char *label)
{
    if (!strcmp(label, "Tables"))     return "TABLE";
    if (!strcmp(label, "Views"))      return "VIEW";
    if (!strcmp(label, "Procedures")) return "PROCEDURE";
    if (!strcmp(label, "Functions"))  return "FUNCTION";
    if (!strcmp(label, "Packages"))   return "PACKAGE";
    if (!strcmp(label, "Sequences"))  return "SEQUENCE";
    if (!strcmp(label, "Triggers"))   return "TRIGGER";
    return nullptr;
}

// Extract DDL for the selected browser object and show it in the viewer.
static void doExtractDdl(HWND hwnd)
{
    HTREEITEM h = TreeView_GetSelection(g_hTree);
    if (!h) return;
    HTREEITEM hp = TreeView_GetParent(g_hTree, h);
    if (!hp) return;   // a category node, nothing to extract

    char name[256] = {0}, cat[256] = {0};
    TVITEMA it; ZeroMemory(&it, sizeof(it));
    it.mask = TVIF_TEXT | TVIF_HANDLE; it.hItem = h;
    it.pszText = name; it.cchTextMax = sizeof(name);
    TreeView_GetItem(g_hTree, &it);

    TVITEMA pit; ZeroMemory(&pit, sizeof(pit));
    pit.mask = TVIF_TEXT | TVIF_HANDLE; pit.hItem = hp;
    pit.pszText = cat; pit.cchTextMax = sizeof(cat);
    TreeView_GetItem(g_hTree, &pit);

    const char *meta = categoryToMetaType(cat);
    if (!meta) return;

    SetCursor(LoadCursor(nullptr, IDC_WAIT));
    std::string ddl = g_db.getDdl(meta, name);
    if (!strcmp(meta, "PACKAGE")) {          // also append the body
        std::string body = g_db.getDdl("PACKAGE_BODY", name);
        if (!body.empty()) ddl += "\n\n" + body;
    }
    SetCursor(LoadCursor(nullptr, IDC_ARROW));

    if (ddl.empty())
        ddl = "-- Could not extract DDL.\n-- " + g_db.lastError();

    showTextViewer(hwnd, std::string("DDL - ") + name, ddl);
}

// Name of the currently selected object node (empty if none / category node).
static std::string selectedObjectName()
{
    HTREEITEM h = TreeView_GetSelection(g_hTree);
    if (!h || !TreeView_GetParent(g_hTree, h)) return "";
    char name[256] = {0};
    TVITEMA it; ZeroMemory(&it, sizeof(it));
    it.mask = TVIF_TEXT | TVIF_HANDLE; it.hItem = h;
    it.pszText = name; it.cchTextMax = sizeof(name);
    TreeView_GetItem(g_hTree, &it);
    return name;
}

// Fetch a table's column names (describe with a no-row query).
static std::vector<std::string> tableColumns(const std::string &table)
{
    QueryResult q = g_db.execute("SELECT * FROM " + table + " WHERE 1=0");
    return q.columns;
}

// ---- Context-aware auto-complete (Ctrl+Space) ---------------------------
static std::unordered_map<std::string, std::vector<std::string>> g_colCache;

static std::vector<std::string> tableColumnsCached(const std::string &tableUp)
{
    auto it = g_colCache.find(tableUp);
    if (it != g_colCache.end()) return it->second;
    std::vector<std::string> cols = tableColumns(tableUp);
    g_colCache[tableUp] = cols;
    return cols;
}

static bool isIdentChar(char c) { return isalnum((unsigned char)c) || c == '_' || c == '$'; }

// Find tables named after FROM / JOIN in the SQL (uppercased names).
static std::vector<std::string> collectTables(const std::string &up)
{
    auto isStop = [](const std::string &w) {
        static const char *st[] = {"WHERE","GROUP","ORDER","HAVING","ON","SET","UNION",
            "MINUS","INTERSECT","START","CONNECT","FETCH","OFFSET","SELECT","VALUES"};
        for (auto *s : st) if (w == s) return true;
        return false;
    };
    std::vector<std::string> out;
    size_t n = up.size();
    auto wordAt = [&](size_t &i) {                 // read identifier, advance i
        std::string w;
        while (i < n && isspace((unsigned char)up[i])) i++;
        while (i < n && (isIdentChar(up[i]) || up[i] == '.')) w += up[i++];
        return w;
    };
    for (size_t i = 0; i + 4 <= n; ++i) {
        bool from = (up.compare(i, 4, "FROM") == 0);
        bool join = (up.compare(i, 4, "JOIN") == 0);
        if (!from && !join) continue;
        bool lb = (i == 0) || !isIdentChar(up[i - 1]);          // word boundary
        bool rb = (i + 4 >= n) || !isIdentChar(up[i + 4]);
        if (!lb || !rb) continue;
        size_t j = i + 4;
        for (;;) {
            std::string id = wordAt(j);
            if (id.empty() || isStop(id)) break;
            std::string t = id;
            size_t dot = t.find('.');
            if (dot != std::string::npos) t = t.substr(dot + 1);  // strip schema
            out.push_back(t);
            // optional alias
            size_t save = j; std::string alias = wordAt(j);
            if (isStop(alias)) { j = save; break; }
            while (j < n && isspace((unsigned char)up[j])) j++;
            if (j < n && up[j] == ',') { j++; if (join) break; continue; }
            break;
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

static std::string toUpper2(const std::string &s)
{
    std::string o; for (char c : s) o += (char)toupper((unsigned char)c); return o;
}

static void showAutoComplete(HWND edit)
{
    if (!g_prefs.autoComplete) return;          // disabled in Preferences
    g_acEdit = edit;
    int len = GetWindowTextLengthA(edit);
    std::vector<char> buf(len + 1, 0);
    GetWindowTextA(edit, buf.data(), len + 1);
    std::string text(buf.data());

    DWORD selA = 0, selB = 0;
    SendMessageA(edit, EM_GETSEL, (WPARAM)&selA, (LPARAM)&selB);
    int caret = (int)ctrlToByte(text, selB);         // control -> byte offset
    if (caret > (int)text.size()) caret = (int)text.size();

    int ws = caret;                                  // find start of typed word (byte)
    while (ws > 0 && isIdentChar(text[ws - 1])) ws--;
    g_acWordStart = (int)byteToCtrl(text, ws);       // store as a control position
    std::string word = text.substr(ws, caret - ws);
    std::string wordUp = toUpper2(word);

    std::string preUp = toUpper2(text.substr(0, ws));
    auto lastKw = [&](std::initializer_list<const char *> kws) {
        long best = -1;
        for (const char *k : kws) {
            std::string key = k;
            size_t pos = preUp.rfind(key);
            while (pos != std::string::npos) {
                bool lb = (pos == 0) || !isIdentChar(preUp[pos - 1]);
                bool rb = (pos + key.size() >= preUp.size()) || !isIdentChar(preUp[pos + key.size()]);
                if (lb && rb) { if ((long)pos > best) best = (long)pos; break; }
                pos = (pos == 0) ? std::string::npos : preUp.rfind(key, pos - 1);
            }
        }
        return best;
    };
    long tPos = lastKw({"FROM", "JOIN", "UPDATE", "INTO"});
    long cPos = lastKw({"SELECT", "WHERE", "SET", "HAVING", "ORDER", "GROUP", " ON ", "AND", "OR"});
    bool wantTables = (tPos >= cPos);

    std::vector<std::string> cands;
    if (wantTables) {
        std::string pat = wordUp.empty() ? "%" : wordUp + "%";
        for (auto &t : queryObjectNames("TABLE", pat)) cands.push_back(t);
        for (auto &v : queryObjectNames("VIEW",  pat)) cands.push_back(v);
    } else {
        std::vector<std::string> tabs = collectTables(toUpper2(text));
        for (auto &t : tabs)
            for (auto &c : tableColumnsCached(t))
                cands.push_back(c);
        // de-dup columns
        std::sort(cands.begin(), cands.end());
        cands.erase(std::unique(cands.begin(), cands.end()), cands.end());
        // filter by typed prefix
        if (!wordUp.empty()) {
            std::vector<std::string> f;
            for (auto &c : cands) if (toUpper2(c).rfind(wordUp, 0) == 0) f.push_back(c);
            cands.swap(f);
        }
    }
    // Always offer matching SQL keywords as a fallback.
    for (auto *k : kSqlKeywords) {
        std::string ks = k;
        if (wordUp.empty() || ks.rfind(wordUp, 0) == 0) cands.push_back(ks);
    }
    // unique, cap
    std::sort(cands.begin(), cands.end());
    cands.erase(std::unique(cands.begin(), cands.end()), cands.end());
    if (cands.empty()) { setStatus("No suggestions."); return; }
    if (cands.size() > 300) cands.resize(300);

    // Position a popup listbox just below the caret.
    POINTL pt; SendMessageA(edit, EM_POSFROMCHAR, (WPARAM)&pt, (LPARAM)caret);
    POINT p = { pt.x, pt.y };
    ClientToScreen(edit, &p);

    if (!g_hAcList) {
        g_hAcList = CreateWindowExA(WS_EX_TOOLWINDOW, "LISTBOX", "",
            WS_POPUP | WS_BORDER | WS_VSCROLL | LBS_NOTIFY | LBS_HASSTRINGS,
            0, 0, 0, 0, g_hMain, nullptr, GetModuleHandle(nullptr), nullptr);
        SendMessageA(g_hAcList, WM_SETFONT, (WPARAM)g_hMono, TRUE);
        g_acOldProc = (WNDPROC)SetWindowLongPtrA(g_hAcList, GWLP_WNDPROC,
                                                 (LONG_PTR)+[](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
            if (m == WM_KEYDOWN) {
                bool accept = g_prefs.acTabAccept ? (w == VK_TAB) : (w == VK_RETURN);
                if (accept) { acAccept(); return 0; }
                if (w == VK_ESCAPE) { acCancel(); return 0; }
                if (w == VK_TAB || w == VK_RETURN) { acCancel(); return 0; }  // other key dismisses
            }
            if (m == WM_LBUTTONDBLCLK) { acAccept(); return 0; }
            if (m == WM_KILLFOCUS)     { ShowWindow(h, SW_HIDE); }
            return CallWindowProcA(g_acOldProc, h, m, w, l);
        });
    }
    SendMessageA(g_hAcList, LB_RESETCONTENT, 0, 0);
    for (auto &c : cands)
        SendMessageA(g_hAcList, LB_ADDSTRING, 0, (LPARAM)c.c_str());
    SendMessageA(g_hAcList, LB_SETCURSEL, 0, 0);

    int rows = (int)cands.size(); if (rows > 12) rows = 12;
    int h = rows * 16 + 4, wpx = 260;
    MoveWindow(g_hAcList, p.x, p.y + 18, wpx, h, TRUE);
    ShowWindow(g_hAcList, SW_SHOWNA);
    SetFocus(g_hAcList);
}

static void acCancel()
{
    if (g_hAcList) ShowWindow(g_hAcList, SW_HIDE);
    if (g_acEdit)  SetFocus(g_acEdit);
}

static void acAccept()
{
    if (!g_hAcList || !g_acEdit) return;
    int sel = (int)SendMessageA(g_hAcList, LB_GETCURSEL, 0, 0);
    if (sel < 0) { acCancel(); return; }
    int tlen = (int)SendMessageA(g_hAcList, LB_GETTEXTLEN, sel, 0);
    std::vector<char> tb(tlen + 1, 0);
    SendMessageA(g_hAcList, LB_GETTEXT, sel, (LPARAM)tb.data());

    DWORD selA = 0, selB = 0;
    SendMessageA(g_acEdit, EM_GETSEL, (WPARAM)&selA, (LPARAM)&selB);
    SendMessageA(g_acEdit, EM_SETSEL, g_acWordStart, selB);     // replace typed word
    SendMessageA(g_acEdit, EM_REPLACESEL, TRUE, (LPARAM)tb.data());

    ShowWindow(g_hAcList, SW_HIDE);
    SetFocus(g_acEdit);
    if (g_prefs.highlight) applySyntax(g_acEdit);
}

// Put generated text into a fresh tab so the user can edit/run it.
static void openTextInNewTab(const std::string &title, const std::string &text)
{
    addTab();
    Tab *t = g_tabs[g_activeTab];
    g_suppressChange = true;
    SetWindowTextA(t->edit, text.c_str());
    g_suppressChange = false;
    t->title = title; t->dirty = true;
    updateTabLabel(g_activeTab);
    if (g_prefs.highlight) applySyntax(t->edit);
}

// The identifier the caret sits on in the active editor (or the selection, if
// any). Handles quoted and schema-qualified names: "HR"."EMP" / hr.emp -> EMP.
// Returns "" when the caret is not on an identifier.
static std::string editorWordAtCaret()
{
    if (!g_hEdit) return "";
    int len = GetWindowTextLengthA(g_hEdit);
    std::vector<char> buf(len + 1, 0);
    GetWindowTextA(g_hEdit, buf.data(), len + 1);
    std::string text(buf.data());

    DWORD a = 0, b = 0;
    SendMessageA(g_hEdit, EM_GETSEL, (WPARAM)&a, (LPARAM)&b);
    std::string w;
    size_t ba = ctrlToByte(text, a), bb = ctrlToByte(text, b);   // control -> byte
    if (b > a) {                                   // explicit selection wins
        w = text.substr(ba, bb - ba);
    } else {
        int caret = (int)ba;
        if (caret < 0) caret = 0;
        if (caret > (int)text.size()) caret = (int)text.size();
        auto isPart = [](char c) { return isIdentChar(c) || c == '.' || c == '"'; };
        int s = caret, e = caret;
        while (s > 0 && isPart(text[s - 1])) s--;
        while (e < (int)text.size() && isPart(text[e])) e++;
        w = text.substr(s, e - s);
    }
    std::string out;                               // strip quotes / surrounding ws
    for (char c : w) if (c != '"' && !isspace((unsigned char)c)) out += c;
    size_t dot = out.rfind('.');                   // schema.object -> object
    if (dot != std::string::npos) out = out.substr(dot + 1);
    return out;
}

// Map an Oracle object_type (USER_OBJECTS) to a DBMS_METADATA type name.
static std::string objectTypeToMeta(const std::string &otype)
{
    std::string m;                       // "PACKAGE BODY" -> "PACKAGE_BODY"
    for (char c : otype) m += (c == ' ') ? '_' : c;
    return m;
}

// Describe ANY object: tables/views show columns; sequences/synonyms show their
// dictionary details; procedures/functions/packages/triggers/types show DDL/source.
static void doDescribe(HWND hwnd, const std::string &nameIn)
{
    std::string name = nameIn.empty() ? selectedObjectName() : nameIn;
    if (name.empty()) { setStatus("Select an object in the tree first."); return; }
    std::string up;
    for (char c : name) { up += (char)toupper((unsigned char)c); if (c == '\'') up += '\''; }

    // Identify the object type (ignore *BODY rows so a package reports as PACKAGE).
    std::string otype;
    {
        QueryResult ot = g_db.execute(
            "SELECT object_type FROM user_objects WHERE object_name='" + up + "' "
            "AND object_type NOT LIKE '% BODY' ORDER BY object_type");
        if (ot.ok && !ot.rows.empty() && !ot.rows[0].empty()) otype = ot.rows[0][0];
    }

    SetCursor(LoadCursor(nullptr, IDC_WAIT));

    // Tables / views (and unknown type) -> column grid first.
    if (otype == "TABLE" || otype == "VIEW" || otype == "MATERIALIZED VIEW" || otype.empty()) {
        std::string sql =
            "SELECT column_id AS \"#\", column_name AS \"COLUMN\", data_type AS \"TYPE\", "
            "CASE WHEN data_type IN ('VARCHAR2','CHAR','NVARCHAR2','NCHAR') THEN data_length "
            "     WHEN data_type='NUMBER' THEN NVL(data_precision,0) ELSE data_length END AS \"SIZE\", "
            "NVL(data_scale,0) AS \"SCALE\", nullable AS \"NULL?\" "
            "FROM user_tab_columns WHERE table_name='" + up + "' ORDER BY column_id";
        QueryResult r = g_db.execute(sql);
        if (r.ok && !r.rows.empty()) {
            SetCursor(LoadCursor(nullptr, IDC_ARROW));
            r.message = "Describe " + name + " - " + std::to_string(r.rows.size()) + " column(s)";
            showComputedResult(r);
            return;
        }
        // no columns: fall through to the other handlers / DDL
    }

    if (otype == "SYNONYM") {
        QueryResult r = g_db.execute(
            "SELECT synonym_name AS \"SYNONYM\", table_owner AS \"TARGET OWNER\", "
            "table_name AS \"TARGET\", db_link AS \"DB LINK\" "
            "FROM user_synonyms WHERE synonym_name='" + up + "'");
        SetCursor(LoadCursor(nullptr, IDC_ARROW));
        if (r.ok && !r.rows.empty()) { r.message = "Describe synonym " + name; showComputedResult(r); return; }
        SetCursor(LoadCursor(nullptr, IDC_WAIT));
    }
    else if (otype == "SEQUENCE") {
        QueryResult r = g_db.execute(
            "SELECT sequence_name AS \"SEQUENCE\", min_value AS \"MIN\", max_value AS \"MAX\", "
            "increment_by AS \"INCR\", last_number AS \"LAST\", cache_size AS \"CACHE\", "
            "cycle_flag AS \"CYCLE\" FROM user_sequences WHERE sequence_name='" + up + "'");
        SetCursor(LoadCursor(nullptr, IDC_ARROW));
        if (r.ok && !r.rows.empty()) { r.message = "Describe sequence " + name; showComputedResult(r); return; }
        SetCursor(LoadCursor(nullptr, IDC_WAIT));
    }

    // Everything else (procedure/function/package/trigger/type/...) -> DDL / source.
    std::string ddl;
    if (!otype.empty()) {
        std::string meta = objectTypeToMeta(otype);
        ddl = g_db.getDdl(meta, up);
        if (meta == "PACKAGE") {
            std::string body = g_db.getDdl("PACKAGE_BODY", up);
            if (!body.empty()) ddl += "\n\n" + body;
        } else if (meta == "TYPE") {
            std::string body = g_db.getDdl("TYPE_BODY", up);
            if (!body.empty()) ddl += "\n\n" + body;
        }
    }
    SetCursor(LoadCursor(nullptr, IDC_ARROW));

    if (!ddl.empty()) {
        showTextViewer(hwnd, "Describe " + name + (otype.empty() ? "" : " (" + otype + ")"), ddl);
        return;
    }
    setStatus(("Couldn't describe " + name +
               (otype.empty() ? " (not found in USER_OBJECTS)." : " (" + otype + ").")).c_str());
}

static void doGenerateInsert(HWND hwnd)
{
    std::string tab = selectedObjectName();
    if (tab.empty()) { setStatus("Select a table in the tree first."); return; }
    std::vector<std::string> cols = tableColumns(tab);
    if (cols.empty()) { setStatus(("Could not read columns for " + tab).c_str()); return; }

    std::string s = "INSERT INTO " + tab + " (\n    ";
    for (size_t i = 0; i < cols.size(); ++i) { if (i) s += ", "; s += cols[i]; }
    s += "\n) VALUES (\n    ";
    for (size_t i = 0; i < cols.size(); ++i) { if (i) s += ", "; s += ":" + cols[i]; }
    s += "\n);\n";
    openTextInNewTab("INSERT " + tab, s);
}

// ---- Dynamic SQL (EXECUTE IMMEDIATE) builder ------------------------------
static std::string g_dynTable; static int g_dynOp = 1; static bool g_dynBind = true;
static std::string g_dynValues, g_dynWhere;

static INT_PTR CALLBACK DynSqlProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG:
        SetDlgItemTextA(dlg, IDC_DYN_TABLE, g_dynTable.c_str());
        CheckRadioButton(dlg, IDC_DYN_SEL, IDC_DYN_DEL,
            g_dynOp == 0 ? IDC_DYN_SEL : g_dynOp == 2 ? IDC_DYN_UPD :
            g_dynOp == 3 ? IDC_DYN_DEL : IDC_DYN_INS);
        CheckDlgButton(dlg, IDC_DYN_BIND, g_dynBind ? BST_CHECKED : BST_UNCHECKED);
        SetDlgItemTextA(dlg, IDC_DYN_VALUES, g_dynValues.c_str());
        SetDlgItemTextA(dlg, IDC_DYN_WHERE,  g_dynWhere.c_str());
        SetFocus(GetDlgItem(dlg, IDC_DYN_TABLE));
        return FALSE;
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            char b[128] = {0};
            GetDlgItemTextA(dlg, IDC_DYN_TABLE, b, sizeof(b)); g_dynTable = b;
            g_dynOp = IsDlgButtonChecked(dlg, IDC_DYN_SEL) ? 0 :
                      IsDlgButtonChecked(dlg, IDC_DYN_UPD) ? 2 :
                      IsDlgButtonChecked(dlg, IDC_DYN_DEL) ? 3 : 1;
            g_dynBind = IsDlgButtonChecked(dlg, IDC_DYN_BIND) == BST_CHECKED;
            char vb[1024] = {0};
            GetDlgItemTextA(dlg, IDC_DYN_VALUES, vb, sizeof(vb)); g_dynValues = vb;
            GetDlgItemTextA(dlg, IDC_DYN_WHERE,  vb, sizeof(vb)); g_dynWhere  = vb;
            EndDialog(dlg, IDOK); return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

// Wrap a piece of SQL as a PL/SQL string literal: surround with ' and double any
// embedded single quotes (the tedious part of writing EXECUTE IMMEDIATE by hand).
static std::string plsqlLit(const std::string &s)
{
    std::string o = "'";
    for (char c : s) { if (c == '\'') o += "''"; else o += c; }
    o += "'";
    return o;
}

// Split a comma-separated values list, respecting single-quoted strings so a comma
// inside 'a, b' doesn't split. Returns [] for blank input.
static std::vector<std::string> splitValues(const std::string &s)
{
    std::vector<std::string> out;
    if (trimStr(s).empty()) return out;
    std::string cur; bool inq = false;
    for (char c : s) {
        if (c == '\'') { inq = !inq; cur += c; }
        else if (c == ',' && !inq) { out.push_back(trimStr(cur)); cur.clear(); }
        else cur += c;
    }
    out.push_back(trimStr(cur));
    return out;
}

static void doDynSql(HWND hwnd)
{
    if (!g_db.isConnected()) {
        MessageBoxA(hwnd, "Connect to a database first.", "Dynamic SQL", MB_ICONINFORMATION);
        return;
    }
    std::string sel = selectedObjectName();
    if (!sel.empty()) g_dynTable = sel;
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE);
    if (DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_DYNSQL), hwnd, DynSqlProc) != IDOK) return;

    std::string tab = trimStr(g_dynTable);
    if (tab.empty()) { setStatus("Enter a table name."); return; }
    std::vector<std::string> cols = tableColumns(tab);
    if (cols.empty()) { setStatus(("Could not read columns for " + tab).c_str()); return; }

    const char *opName = g_dynOp == 0 ? "SELECT" : g_dynOp == 2 ? "UPDATE" :
                         g_dynOp == 3 ? "DELETE" : "INSERT";

    std::vector<std::string> uVals = splitValues(g_dynValues);
    std::string uWhere = trimStr(g_dynWhere);
    bool useVals = !uVals.empty();

    std::vector<std::string> usingNames;    // bind names for USING, in emitted order
    int bindN = 0;
    auto valFor = [&](size_t i, const std::string &col) -> std::string {
        if (useVals) return (i < uVals.size() ? uVals[i] : std::string("NULL"));  // user value, verbatim
        if (g_dynBind) { ++bindN; usingNames.push_back("p_" + col); return ":" + std::to_string(bindN); }
        return "'<" + col + ">'";
    };
    auto buildWhere = [&]() -> std::string {                 // WHERE for UPDATE/DELETE/SELECT
        if (!uWhere.empty()) return " WHERE " + uWhere;      // user-typed (escaped into the string)
        if (g_dynOp == 2 || g_dynOp == 3) {                  // default key when none given
            if (g_dynBind) { ++bindN; usingNames.push_back("p_rowid"); return " WHERE ROWID = :" + std::to_string(bindN); }
            return " WHERE ROWID = '<rowid>'";
        }
        return "";
    };
    size_t ncol = cols.size();                              // columns receiving a value
    if (useVals && uVals.size() < ncol) ncol = uVals.size();

    std::string inner;
    if (g_dynOp == 0) {                                       // SELECT
        inner = "SELECT ";
        for (size_t i = 0; i < cols.size(); ++i) { if (i) inner += ", "; inner += cols[i]; }
        inner += " FROM " + tab + buildWhere();
    } else if (g_dynOp == 1) {                                // INSERT
        inner = "INSERT INTO " + tab + " (";
        for (size_t i = 0; i < ncol; ++i) { if (i) inner += ", "; inner += cols[i]; }
        inner += ") VALUES (";
        for (size_t i = 0; i < ncol; ++i) { if (i) inner += ", "; inner += valFor(i, cols[i]); }
        inner += ")";
    } else if (g_dynOp == 2) {                                // UPDATE
        inner = "UPDATE " + tab + " SET ";
        for (size_t i = 0; i < ncol; ++i) { if (i) inner += ", "; inner += cols[i] + " = " + valFor(i, cols[i]); }
        inner += buildWhere();
    } else {                                                  // DELETE
        inner = "DELETE FROM " + tab + buildWhere();
    }

    std::string usingClause;
    if (g_dynBind && !usingNames.empty()) {
        usingClause = "\n  USING ";
        for (size_t i = 0; i < usingNames.size(); ++i) { if (i) usingClause += ", "; usingClause += usingNames[i]; }
    }

    std::string out = "-- Dynamic " + std::string(opName) + " for " + tab + "  (EXECUTE IMMEDIATE)\n";
    if (g_dynOp == 0) {
        out += "-- A dynamic SELECT needs a ref cursor (many rows) or INTO (one row).\n";
        out += "OPEN l_cur FOR " + plsqlLit(inner) + ";\n\n";
        out += "-- single row:\n-- EXECUTE IMMEDIATE " + plsqlLit(inner) + "\n--   INTO ";
        for (size_t i = 0; i < cols.size(); ++i) { if (i) out += ", "; out += "l_" + cols[i]; }
        out += ";\n";
    } else {
        out += "EXECUTE IMMEDIATE " + plsqlLit(inner) + usingClause + ";\n";
        if (!g_dynBind && !useVals)
            out += "-- Replace <..> with values; quotes are doubled ('') inside the string;\n"
                   "-- remove the quotes around numeric columns.\n";
    }
    openTextInNewTab("Dynamic " + tab, out);
    setStatus(("Generated dynamic " + std::string(opName) + " for " + tab).c_str());
}

// ---- 3D schema view -------------------------------------------------------
// Reads tables/columns/foreign keys and writes an interactive three.js (WebGL)
// page, then opens it in the default browser. Tables are 3D nodes, FKs are edges,
// clicking a table shows its columns. (Needs internet for the three.js CDN.)
static void doSchema3D(HWND hwnd)
{
    if (!g_db.isConnected()) {
        MessageBoxA(hwnd, "Connect to a database first.", "3D Schema View", MB_ICONINFORMATION);
        return;
    }
    setStatus("Building 3D schema view...");
    QueryResult tc = g_db.execute(
        "SELECT table_name, column_name, data_type FROM user_tab_columns "
        "ORDER BY table_name, column_id", 0);
    if (!tc.ok) {
        MessageBoxA(hwnd, ("Could not read columns:\n" + tc.message).c_str(),
                    "3D Schema View", MB_ICONERROR);
        return;
    }
    std::vector<std::string> tnames;
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> tmap;
    for (auto& row : tc.rows) {
        if (row.size() < 3) continue;
        const std::string& t = row[0];
        if (!tmap.count(t)) tnames.push_back(t);
        tmap[t].push_back(std::make_pair(row[1], row[2]));
    }
    if (tnames.empty()) {
        MessageBoxA(hwnd, "No tables found in your schema.", "3D Schema View", MB_ICONINFORMATION);
        return;
    }
    QueryResult fk = g_db.execute(
        "SELECT a.table_name, cpk.table_name "
        "FROM user_constraints a JOIN user_constraints cpk "
        "ON a.r_constraint_name = cpk.constraint_name "
        "WHERE a.constraint_type = 'R'", 0);
    std::vector<std::pair<std::string, std::string>> edges;
    if (fk.ok) for (auto& row : fk.rows) if (row.size() >= 2)
        edges.push_back(std::make_pair(row[0], row[1]));

    // JSON payload {tables:[{name,cols:[{n,t}]}], edges:[{a,b}]}
    std::string j = "{\"tables\":[";
    for (size_t i = 0; i < tnames.size(); ++i) {
        if (i) j += ",";
        j += "{\"name\":\"" + jsonEsc(tnames[i]) + "\",\"cols\":[";
        auto& cols = tmap[tnames[i]];
        for (size_t k = 0; k < cols.size(); ++k) {
            if (k) j += ",";
            j += "{\"n\":\"" + jsonEsc(cols[k].first) + "\",\"t\":\"" + jsonEsc(cols[k].second) + "\"}";
        }
        j += "]}";
    }
    j += "],\"edges\":[";
    for (size_t i = 0; i < edges.size(); ++i) {
        if (i) j += ",";
        j += "{\"a\":\"" + jsonEsc(edges[i].first) + "\",\"b\":\"" + jsonEsc(edges[i].second) + "\"}";
    }
    j += "]}";

    std::string html = std::string(R"HTML(<!DOCTYPE html>
<html><head><meta charset="utf-8"><title>DPSQLStudio - 3D Schema</title>
<style>
 html,body{margin:0;height:100%;background:#0d1117;color:#e6edf3;font-family:Segoe UI,Arial,sans-serif;overflow:hidden}
 #panel{position:fixed;top:0;right:0;width:300px;max-height:100%;overflow:auto;background:rgba(22,27,34,.96);
        border-left:1px solid #30363d;padding:12px 14px;box-sizing:border-box;display:none}
 #panel h2{margin:0 0 8px;font-size:15px;color:#58a6ff;word-break:break-all}
 #panel table{width:100%;border-collapse:collapse;font-size:12px}
 #panel td{padding:2px 4px;border-bottom:1px solid #21262d}
 #panel .t{color:#8b949e;text-align:right}
 #title{position:fixed;left:12px;top:10px;font-size:14px}
 #hint{position:fixed;left:12px;bottom:10px;font-size:12px;color:#8b949e}
</style></head><body>
<div id="title">3D Schema</div>
<div id="hint">drag = rotate &nbsp; wheel = zoom &nbsp; click a table = columns &nbsp; (needs internet for three.js)</div>
<div id="panel"></div>
<script src="https://cdnjs.cloudflare.com/ajax/libs/three.js/r128/three.min.js"></script>
<script src="https://cdn.jsdelivr.net/npm/three@0.128.0/examples/js/controls/OrbitControls.js"></script>
<script>
const DATA = )HTML") + j + std::string(R"HTML(;
(function(){
 if(typeof THREE==="undefined"){document.body.innerHTML=
   '<div style="padding:24px">Could not load three.js (no internet?). Schema was generated: '+
   DATA.tables.length+' tables, '+DATA.edges.length+' relationships.</div>';return;}
 const W=()=>innerWidth,H=()=>innerHeight;
 const scene=new THREE.Scene();scene.background=new THREE.Color(0x0d1117);
 const camera=new THREE.PerspectiveCamera(60,W()/H(),0.1,8000);
 const renderer=new THREE.WebGLRenderer({antialias:true});
 renderer.setPixelRatio(devicePixelRatio);renderer.setSize(W(),H());
 document.body.appendChild(renderer.domElement);
 const controls=new THREE.OrbitControls(camera,renderer.domElement);
 scene.add(new THREE.AmbientLight(0xffffff,0.75));
 const dl=new THREE.DirectionalLight(0xffffff,0.6);dl.position.set(1,1,1);scene.add(dl);
 const n=DATA.tables.length,R=18+n*1.7,idx={};
 DATA.tables.forEach((t,i)=>idx[t.name]=i);
 function fib(i){const off=2/n,y=i*off-1+off/2,r=Math.sqrt(Math.max(0,1-y*y)),
   phi=i*Math.PI*(3-Math.sqrt(5));return new THREE.Vector3(Math.cos(phi)*r*R,y*R,Math.sin(phi)*r*R);}
 function label(text){const c=document.createElement('canvas'),x=c.getContext('2d');
   x.font='24px Segoe UI,Arial';const w=Math.ceil(x.measureText(text).width)+20;c.width=w;c.height=34;
   x.font='24px Segoe UI,Arial';x.fillStyle='rgba(31,111,235,.92)';x.fillRect(0,0,w,34);
   x.fillStyle='#fff';x.textBaseline='middle';x.fillText(text,10,18);
   const sp=new THREE.Sprite(new THREE.SpriteMaterial({map:new THREE.CanvasTexture(c),depthTest:false}));
   sp.scale.set(w/9,34/9,1);return sp;}
 const nodes=[],pos=[];
 DATA.tables.forEach((t,i)=>{const p=fib(i);pos.push(p);
   const cube=new THREE.Mesh(new THREE.BoxGeometry(4,4,4),new THREE.MeshLambertMaterial({color:0x2ea043}));
   cube.position.copy(p);cube.userData.i=i;scene.add(cube);nodes.push(cube);
   const lb=label(t.name);lb.position.copy(p).add(new THREE.Vector3(0,4.5,0));scene.add(lb);});
 const lp=[];DATA.edges.forEach(e=>{if(idx[e.a]!=null&&idx[e.b]!=null){lp.push(pos[idx[e.a]],pos[idx[e.b]]);}});
 if(lp.length){const g=new THREE.BufferGeometry().setFromPoints(lp);
   scene.add(new THREE.LineSegments(g,new THREE.LineBasicMaterial({color:0x58a6ff,transparent:true,opacity:.5})));}
 camera.position.set(0,0,R*2.4);controls.update();
 const ray=new THREE.Raycaster(),m=new THREE.Vector2();
 renderer.domElement.addEventListener('click',ev=>{
   m.x=(ev.clientX/W())*2-1;m.y=-(ev.clientY/H())*2+1;ray.setFromCamera(m,camera);
   const hit=ray.intersectObjects(nodes)[0],pnl=document.getElementById('panel');
   if(hit){const t=DATA.tables[hit.object.userData.i];let h='<h2>'+t.name+'</h2><table>';
     t.cols.forEach(c=>{h+='<tr><td>'+c.n+'</td><td class="t">'+c.t+'</td></tr>';});
     pnl.innerHTML=h+'</table>';pnl.style.display='block';}else pnl.style.display='none';});
 addEventListener('resize',()=>{camera.aspect=W()/H();camera.updateProjectionMatrix();renderer.setSize(W(),H());});
 (function loop(){requestAnimationFrame(loop);controls.update();renderer.render(scene,camera);})();
})();
</script></body></html>)HTML");

    std::string dir = g_prefs.workspace.empty() ? std::string(".") : g_prefs.workspace;
    std::string path = dir + "\\schema3d.html";
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) {
        char tmp[MAX_PATH] = {0}; GetTempPathA(MAX_PATH, tmp);
        path = std::string(tmp) + "schema3d.html";
        f = fopen(path.c_str(), "wb");
    }
    if (!f) { MessageBoxA(hwnd, "Could not write the 3D view file.", "3D Schema View", MB_ICONERROR); return; }
    fwrite(html.data(), 1, html.size(), f);
    fclose(f);
    ShellExecuteA(hwnd, "open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    setStatus(("3D schema view (" + std::to_string(tnames.size()) + " tables): " + path).c_str());
}

static void doGenerateUpdate(HWND hwnd)
{
    std::string tab = selectedObjectName();
    if (tab.empty()) { setStatus("Select a table in the tree first."); return; }
    std::vector<std::string> cols = tableColumns(tab);
    if (cols.empty()) { setStatus(("Could not read columns for " + tab).c_str()); return; }

    std::string s = "UPDATE " + tab + " SET\n";
    for (size_t i = 0; i < cols.size(); ++i) {
        s += "    " + cols[i] + " = :" + cols[i];
        s += (i + 1 < cols.size()) ? ",\n" : "\n";
    }
    s += "WHERE " + (cols.empty() ? std::string("<key>") : cols[0]) + " = :"
       + (cols.empty() ? std::string("key") : cols[0]) + ";\n";
    openTextInNewTab("UPDATE " + tab, s);
}

// ---- saved connections -------------------------------------------------
// Profiles are stored in %APPDATA%\DPSQLStudio\connections.ini.
//
// The password (when the user opts in to saving it) is encrypted with the
// Windows Data Protection API, scoped to the current Windows user account - see
// encodeSecret()/decodeSecret() below. Legacy plain-text files still load.
struct SavedConn {
    std::string name, wallet, service, user, password, host;
    int  port    = 0;
    bool savePwd = false;   // only store the password if the user opts in
};
static std::vector<SavedConn> g_conns;
static bool g_pwdShown = false;   // password reveal toggle in the connect dialog

// Password storage uses the Windows Data Protection API (DPAPI). The ciphertext
// is tied to the current Windows user account, so the connections.ini file is
// useless if copied to another machine or user. Stored values are base64 with a
// "1:" prefix; values WITHOUT the prefix are treated as legacy plain text, so
// older connections.ini files keep working.
static std::string b64encode(const BYTE *data, DWORD len)
{
    DWORD outLen = 0;
    CryptBinaryToStringA(data, len, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &outLen);
    if (!outLen) return "";
    std::string out(outLen, '\0');
    CryptBinaryToStringA(data, len, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, &out[0], &outLen);
    while (!out.empty() && (out.back() == '\0' || out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}
static std::vector<BYTE> b64decode(const std::string &s)
{
    DWORD outLen = 0;
    if (!CryptStringToBinaryA(s.c_str(), (DWORD)s.size(), CRYPT_STRING_BASE64, nullptr, &outLen, nullptr, nullptr)) return {};
    std::vector<BYTE> out(outLen ? outLen : 1);
    if (!CryptStringToBinaryA(s.c_str(), (DWORD)s.size(), CRYPT_STRING_BASE64, out.data(), &outLen, nullptr, nullptr)) return {};
    out.resize(outLen);
    return out;
}
static std::string encodeSecret(const std::string &s)
{
    if (s.empty()) return "";
    DATA_BLOB in, out;
    in.pbData = (BYTE *)s.data(); in.cbData = (DWORD)s.size();
    if (!CryptProtectData(&in, L"DPSQLStudio password", nullptr, nullptr, nullptr, 0, &out))
        return s;                                   // DPAPI unavailable -> store as-is
    std::string b64 = b64encode(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return "1:" + b64;                              // "1:" marks an encrypted value
}
static std::string decodeSecret(const std::string &s)
{
    if (s.empty()) return "";
    if (s.rfind("1:", 0) != 0) return s;            // legacy plain text
    std::vector<BYTE> bytes = b64decode(s.substr(2));
    if (bytes.empty()) return "";
    DATA_BLOB in, out;
    in.pbData = bytes.data(); in.cbData = (DWORD)bytes.size();
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, 0, &out)) return "";
    std::string r((char *)out.pbData, out.cbData);
    LocalFree(out.pbData);
    return r;
}

static std::string connFilePath()
{
    if (!g_prefs.workspace.empty()) {
        std::string dir = g_prefs.workspace + "\\config";
        CreateDirectoryA(g_prefs.workspace.c_str(), nullptr);
        CreateDirectoryA(dir.c_str(), nullptr);
        return dir + "\\connections.ini";
    }
    const char *ad = getenv("APPDATA");
    std::string dir = ad ? ad : ".";
    dir += "\\DPSQLStudio";
    CreateDirectoryA(dir.c_str(), nullptr);
    return dir + "\\connections.ini";
}

static void loadConns()
{
    g_conns.clear();
    FILE *f = fopen(connFilePath().c_str(), "rb");
    if (!f) return;
    char line[2048];
    SavedConn cur; bool have = false;
    while (fgets(line, sizeof(line), f)) {
        std::string s(line);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        if (s.empty()) continue;
        if (s.front() == '[' && s.back() == ']') {
            if (have) g_conns.push_back(cur);
            cur = SavedConn();
            cur.name = s.substr(1, s.size() - 2);
            have = true;
        } else {
            size_t eq = s.find('=');
            if (eq == std::string::npos) continue;
            std::string k = s.substr(0, eq), v = s.substr(eq + 1);
            if      (k == "wallet")   cur.wallet   = v;
            else if (k == "service")  cur.service  = v;
            else if (k == "user")     cur.user     = v;
            else if (k == "savepwd")  cur.savePwd  = (atoi(v.c_str()) != 0);
            else if (k == "password") cur.password = decodeSecret(v);
            else if (k == "host")     cur.host     = v;
            else if (k == "port")     cur.port     = atoi(v.c_str());
        }
    }
    if (have) g_conns.push_back(cur);
    fclose(f);
}

static void saveConns()
{
    FILE *f = fopen(connFilePath().c_str(), "wb");
    if (!f) return;
    for (const auto &c : g_conns) {
        fprintf(f, "[%s]\n", c.name.c_str());
        fprintf(f, "wallet=%s\n",   c.wallet.c_str());
        fprintf(f, "service=%s\n",  c.service.c_str());
        fprintf(f, "user=%s\n",     c.user.c_str());
        fprintf(f, "savepwd=%d\n",  c.savePwd ? 1 : 0);
        fprintf(f, "password=%s\n", c.savePwd ? encodeSecret(c.password).c_str() : "");
        fprintf(f, "host=%s\n",     c.host.c_str());
        fprintf(f, "port=%d\n\n",   c.port);
    }
    fclose(f);
}

// ---- preferences storage ----
static std::string prefsFilePath()
{
    const char *ad = getenv("APPDATA");
    std::string dir = ad ? ad : ".";
    dir += "\\DPSQLStudio";
    CreateDirectoryA(dir.c_str(), nullptr);
    return dir + "\\settings.ini";
}

// The settings file kept inside the user-provided workspace folder. This is the
// authoritative copy: when a workspace is set, layout (window size, splitter/dock
// sizes, visible tools) is saved here and reloaded from here next launch. The AppData
// copy above is still written as a bootstrap so we can find the workspace path before
// this file is read. Empty when no workspace is configured.
static std::string workspacePrefsPath()
{
    if (g_prefs.workspace.empty()) return "";
    return g_prefs.workspace + "\\settings.ini";
}

static void loadPrefsFrom(const std::string &path)
{
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return;
    g_recent.clear();   // recent-file list comes wholesale from this file (no dup across copies)
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        std::string s(line);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        size_t eq = s.find('=');
        if (eq == std::string::npos) continue;
        std::string k = s.substr(0, eq), v = s.substr(eq + 1);
        if      (k == "datefmt")   g_prefs.dateFmt   = v;
        else if (k == "decimals")  g_prefs.decimals  = atoi(v.c_str());
        else if (k == "thousands") g_prefs.thousands = (atoi(v.c_str()) != 0);
        else if (k == "plainids")  g_prefs.plainIds  = (atoi(v.c_str()) != 0);
        else if (k == "importprefix") g_prefs.importPrefix = v;
        else if (k == "importschema") g_prefs.importSchema = v;
        else if (k == "bgimport")     g_prefs.bgImport     = (atoi(v.c_str()) != 0);
        else if (k == "workspace") g_prefs.workspace = v;
        else if (k == "semicolon") g_prefs.semicolonSep = (atoi(v.c_str()) != 0);
        else if (k == "highlight") g_prefs.highlight    = (atoi(v.c_str()) != 0);
        else if (k == "autoupper") g_prefs.autoUpper    = (atoi(v.c_str()) != 0);
        else if (k == "dbmsoutput") g_prefs.captureOutput = (atoi(v.c_str()) != 0);
        else if (k == "floatmsg")   g_prefs.floatMessages = (atoi(v.c_str()) != 0);
        else if (k == "showgutter") g_prefs.showGutter    = (atoi(v.c_str()) != 0);
        else if (k == "wordwrap")   g_prefs.wordWrap      = (atoi(v.c_str()) != 0);
        else if (k == "charcount")  g_prefs.charCount     = (atoi(v.c_str()) != 0);
        else if (k == "editfontpx") g_prefs.editFontPx    = atoi(v.c_str());
        else if (k == "tabwidth")   { g_prefs.tabWidth = atoi(v.c_str()); if (g_prefs.tabWidth < 1) g_prefs.tabWidth = 1; if (g_prefs.tabWidth > 16) g_prefs.tabWidth = 16; }
        else if (k == "showwhitespace") g_prefs.showWhitespace = (atoi(v.c_str()) != 0);
        else if (k == "nullblank")  g_prefs.nullBlank    = (atoi(v.c_str()) != 0);
        else if (k == "dockconns")  g_prefs.dockConns    = (atoi(v.c_str()) != 0);
        else if (k == "oraclepath") g_prefs.oracleClientPath = v;
        else if (k == "maxrows")    g_prefs.maxRows = atoi(v.c_str());
        else if (k == "autocommit") g_prefs.autoCommit   = (atoi(v.c_str()) != 0);
        else if (k == "celledit")   g_prefs.cellEdit     = (atoi(v.c_str()) != 0);
        else if (k == "rollbackonclose") g_prefs.rollbackOnClose = (atoi(v.c_str()) != 0);
        else if (k == "autocomplete") g_prefs.autoComplete = (atoi(v.c_str()) != 0);
        else if (k == "actab")        g_prefs.acTabAccept  = (atoi(v.c_str()) != 0);
        else if (k == "expertmode")   g_prefs.expertMode   = (atoi(v.c_str()) != 0);
        else if (k == "theme")      g_prefs.theme        = atoi(v.c_str());
        else if (k == "winx")       g_prefs.winX  = atoi(v.c_str());
        else if (k == "winy")       g_prefs.winY  = atoi(v.c_str());
        else if (k == "winw")       g_prefs.winW  = atoi(v.c_str());
        else if (k == "winh")       g_prefs.winH  = atoi(v.c_str());
        else if (k == "winmax")     g_prefs.winMax = (atoi(v.c_str()) != 0);
        else if (k == "treew")      g_prefs.saveTreeW   = atoi(v.c_str());
        else if (k == "outputh")    g_prefs.saveOutputH = atoi(v.c_str());
        else if (k == "connh")      g_prefs.saveConnH   = atoi(v.c_str());
        else if (k == "editratio")  g_prefs.saveEditRatio = atof(v.c_str());
        else if (k == "conncolorid") g_prefs.connColorId = atoi(v.c_str());
        else if (k.size() > 6 && k.compare(0, 6, "recent") == 0 && isdigit((unsigned char)k[6])) {
            if (!v.empty() && (int)g_recent.size() < kMaxRecent) g_recent.push_back(v);
        }
    }
    fclose(f);
}

// Load order: the AppData copy first (it tells us where the workspace is and is the
// fallback when no workspace is set), then the workspace copy on top so the provided
// folder's saved layout wins. Reading the AppData copy first means workspacePrefsPath()
// is resolved before we try to read it.
static void loadPrefs()
{
    loadPrefsFrom(prefsFilePath());                 // %APPDATA%\DPSQLStudio\settings.ini
    std::string wp = workspacePrefsPath();
    if (!wp.empty()) loadPrefsFrom(wp);             // <workspace>\settings.ini (authoritative)
}

static void savePrefsTo(const std::string &path)
{
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) return;
    fprintf(f, "; DPSQLStudio settings - edited in Tools > Preferences.\n");
    fprintf(f, "; Lines starting with ';' are comments. Do not rename the keys.\n\n");

    fprintf(f, "; ---- Display & formatting ----\n");
    fprintf(f, "theme=%d\n",      g_prefs.theme);
    fprintf(f, "datefmt=%s\n",    g_prefs.dateFmt.c_str());
    fprintf(f, "decimals=%d\n",   g_prefs.decimals);
    fprintf(f, "thousands=%d\n",  g_prefs.thousands ? 1 : 0);
    fprintf(f, "plainids=%d\n",   g_prefs.plainIds ? 1 : 0);
    fprintf(f, "importprefix=%s\n", g_prefs.importPrefix.c_str());
    fprintf(f, "importschema=%s\n", g_prefs.importSchema.c_str());
    fprintf(f, "bgimport=%d\n",   g_prefs.bgImport ? 1 : 0);
    fprintf(f, "highlight=%d\n",  g_prefs.highlight ? 1 : 0);
    fprintf(f, "autoupper=%d\n",  g_prefs.autoUpper ? 1 : 0);
    fprintf(f, "showgutter=%d\n", g_prefs.showGutter ? 1 : 0);
    fprintf(f, "wordwrap=%d\n",   g_prefs.wordWrap ? 1 : 0);
    fprintf(f, "charcount=%d\n",  g_prefs.charCount ? 1 : 0);
    fprintf(f, "editfontpx=%d\n", g_prefs.editFontPx);
    fprintf(f, "tabwidth=%d\n",   g_prefs.tabWidth);

    fprintf(f, "\n; ---- Editor & query ----\n");
    fprintf(f, "semicolon=%d\n",    g_prefs.semicolonSep ? 1 : 0);
    fprintf(f, "maxrows=%d\n",      g_prefs.maxRows);
    fprintf(f, "autocomplete=%d\n", g_prefs.autoComplete ? 1 : 0);
    fprintf(f, "actab=%d\n",        g_prefs.acTabAccept ? 1 : 0);
    fprintf(f, "expertmode=%d\n",   g_prefs.expertMode ? 1 : 0);
    fprintf(f, "celledit=%d\n",     g_prefs.cellEdit ? 1 : 0);
    fprintf(f, "showwhitespace=%d\n", g_prefs.showWhitespace ? 1 : 0);
    fprintf(f, "nullblank=%d\n",      g_prefs.nullBlank ? 1 : 0);
    fprintf(f, "dockconns=%d\n",      g_prefs.dockConns ? 1 : 0);

    fprintf(f, "\n; ---- Output & messages ----\n");
    fprintf(f, "dbmsoutput=%d\n", g_prefs.captureOutput ? 1 : 0);
    fprintf(f, "floatmsg=%d\n",   g_prefs.floatMessages ? 1 : 0);

    fprintf(f, "\n; ---- Connection ----\n");
    fprintf(f, "oraclepath=%s\n",      g_prefs.oracleClientPath.c_str());
    fprintf(f, "workspace=%s\n",       g_prefs.workspace.c_str());
    fprintf(f, "autocommit=%d\n",      g_prefs.autoCommit ? 1 : 0);
    fprintf(f, "rollbackonclose=%d\n", g_prefs.rollbackOnClose ? 1 : 0);
    fprintf(f, "conncolorid=%d\n",     g_prefs.connColorId);

    fprintf(f, "\n; ---- Window layout (managed automatically) ----\n");
    fprintf(f, "winx=%d\n",   g_prefs.winX);
    fprintf(f, "winy=%d\n",   g_prefs.winY);
    fprintf(f, "winw=%d\n",   g_prefs.winW);
    fprintf(f, "winh=%d\n",   g_prefs.winH);
    fprintf(f, "winmax=%d\n", g_prefs.winMax ? 1 : 0);
    fprintf(f, "treew=%d\n",  g_prefs.saveTreeW);
    fprintf(f, "outputh=%d\n", g_prefs.saveOutputH);
    fprintf(f, "connh=%d\n",   g_prefs.saveConnH);
    fprintf(f, "editratio=%.4f\n", g_prefs.saveEditRatio);

    if (!g_recent.empty()) {
        fprintf(f, "\n; ---- Recent files ----\n");
        for (size_t i = 0; i < g_recent.size(); ++i)
            fprintf(f, "recent%d=%s\n", (int)i, g_recent[i].c_str());
    }
    fclose(f);
}

// Write the AppData copy (bootstrap + fallback, always) and, when a workspace folder
// is configured, an authoritative copy inside that provided folder so size / visible
// tools / dock layout reload from there next launch.
static void savePrefs()
{
    savePrefsTo(prefsFilePath());
    std::string wp = workspacePrefsPath();
    if (!wp.empty()) {
        CreateDirectoryA(g_prefs.workspace.c_str(), nullptr);   // ensure the folder exists
        savePrefsTo(wp);
    }
}

// Map a Connection-Color menu id to a tint (CLR_NONE for "None").
static COLORREF connColorFromId(int id)
{
    switch (id) {
        case ID_CONNCLR_RED:    return RGB(200, 60, 60);
        case ID_CONNCLR_AMBER:  return RGB(220, 160, 40);
        case ID_CONNCLR_GREEN:  return RGB(40, 160, 70);
        case ID_CONNCLR_BLUE:   return RGB(30, 110, 200);
        case ID_CONNCLR_PURPLE: return RGB(140, 80, 170);
        default:                return CLR_NONE;
    }
}
// Apply a connection tint (updates state, menu radio, and repaints the bar).
static void applyConnColor(int id)
{
    if (id < ID_CONNCLR_NONE || id > ID_CONNCLR_PURPLE) id = ID_CONNCLR_NONE;
    g_connColor = connColorFromId(id);
    g_prefs.connColorId = id;
    if (g_hMain)
        CheckMenuRadioItem(GetMenu(g_hMain), ID_CONNCLR_NONE, ID_CONNCLR_PURPLE, id, MF_BYCOMMAND);
    if (g_hStatus) InvalidateRect(g_hStatus, nullptr, TRUE);
}

// Before ending a session (disconnect / exit) with pending DML, ask the user.
// Returns true if the caller should proceed with the close, false to cancel it.
// The default highlighted button follows g_prefs.rollbackOnClose, but we always ask.
static bool confirmCloseUncommitted(HWND hwnd)
{
    if (!g_uncommitted || !g_db.isConnected()) return true;   // nothing pending
    UINT def = g_prefs.rollbackOnClose ? MB_DEFBUTTON2 : MB_DEFBUTTON1;
    int r = MessageBoxA(hwnd,
        "You have uncommitted changes.\n\n"
        "Yes\t=  Commit them, then continue\n"
        "No\t=  Roll them back, then continue\n"
        "Cancel\t=  Stay (don't close)",
        "Uncommitted changes",
        MB_YESNOCANCEL | MB_ICONWARNING | def);
    if (r == IDCANCEL) return false;
    if (r == IDYES) { g_db.commit();   setStatus("Committed."); }
    else            { g_db.rollback(); setStatus("Rolled back."); }
    g_uncommitted = false;
    updateTitle();
    clearDirtyHighlights();
    return true;
}

// Like the above, but checks EVERY open connection (used on application exit so
// pending changes in a background connection aren't silently lost).
static bool confirmCloseAllUncommitted(HWND hwnd)
{
    int saved = g_activeSlot;
    for (int i = 0; i < (int)g_connSlots.size(); ++i) {
        if (!g_connSlots[i]->db->isConnected() || !g_connSlots[i]->uncommitted) continue;
        g_activeSlot = i;                          // target this slot for the prompt/commit
        if (!confirmCloseUncommitted(hwnd)) { g_activeSlot = saved; updateTitle(); return false; }
    }
    g_activeSlot = (saved < (int)g_connSlots.size()) ? saved : 0;
    updateTitle();
    return true;
}

// ---- Persistent sheets (stored under <workspace>\sheets) -----------------
static std::string sheetsDir()
{
    if (g_prefs.workspace.empty()) return "";        // no workspace -> in-memory only
    return g_prefs.workspace + "\\sheets";
}
static std::string sheetEsc(const std::string &s)
{
    std::string o;
    for (char c : s) {
        switch (c) {
            case '\\': o += "\\\\"; break;
            case '\t': o += "\\t";  break;
            case '\r': o += "\\r";  break;
            case '\n': o += "\\n";  break;
            default:   o += c;      break;
        }
    }
    return o;
}
static std::string sheetUnesc(const std::string &s)
{
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char n = s[++i];
            o += (n == 't') ? '\t' : (n == 'r') ? '\r' : (n == 'n') ? '\n' : n;
        } else o += s[i];
    }
    return o;
}

// Write every in-memory sheet to disk, replacing previous files. BLOB bytes are
// not persisted; cells keep the text shown in the grid.
static void persistAllSheets()
{
    std::string dir = sheetsDir();
    if (dir.empty()) return;
    CreateDirectoryA(g_prefs.workspace.c_str(), nullptr);
    CreateDirectoryA(dir.c_str(), nullptr);
    WIN32_FIND_DATAA fd;                              // clear old files first
    HANDLE h = FindFirstFileA((dir + "\\*.dpsheet").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do { DeleteFileA((dir + "\\" + fd.cFileName).c_str()); }
        while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    for (size_t i = 0; i < g_datasets.size(); ++i) {
        const NamedDataset &d = g_datasets[i];
        char fn[64]; wsprintfA(fn, "sheet_%02u.dpsheet", (unsigned)i);
        FILE *f = fopen((dir + "\\" + fn).c_str(), "wb");
        if (!f) continue;
        fprintf(f, "DPSHEET1\n%s\n%u\n", sheetEsc(d.name).c_str(),
                (unsigned)d.data.columns.size());
        for (auto &c : d.data.columns) fprintf(f, "%s\n", sheetEsc(c).c_str());
        for (auto &row : d.data.rows) {
            std::string line;
            for (size_t c = 0; c < row.size(); ++c) { if (c) line += '\t'; line += sheetEsc(row[c]); }
            fprintf(f, "%s\n", line.c_str());
        }
        fclose(f);
    }
}

// Load saved sheets from disk into g_datasets (startup; respects the 25 cap).
static void loadSheetsFromDisk()
{
    std::string dir = sheetsDir();
    if (dir.empty()) return;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((dir + "\\*.dpsheet").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (g_datasets.size() >= 25) break;
        FILE *f = fopen((dir + "\\" + fd.cFileName).c_str(), "rb");
        if (!f) continue;
        std::string all; char buf[4096]; size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) all.append(buf, n);
        fclose(f);
        std::vector<std::string> lines; std::string cur;
        for (char c : all) {
            if (c == '\n') { lines.push_back(cur); cur.clear(); }
            else if (c != '\r') cur += c;
        }
        if (!cur.empty()) lines.push_back(cur);
        if (lines.size() < 3 || lines[0] != "DPSHEET1") continue;
        NamedDataset d;
        d.name = sheetUnesc(lines[1]);
        int ncols = atoi(lines[2].c_str());
        if (ncols < 0) ncols = 0;
        size_t li = 3;
        for (int c = 0; c < ncols && li < lines.size(); ++c, ++li)
            d.data.columns.push_back(sheetUnesc(lines[li]));
        d.data.colKind.assign(d.data.columns.size(), 0);   // text on reload
        for (; li < lines.size(); ++li) {
            std::vector<std::string> row; std::string cell;
            const std::string &ln = lines[li];
            for (size_t k = 0; k < ln.size(); ++k) {
                if (ln[k] == '\t') { row.push_back(sheetUnesc(cell)); cell.clear(); }
                else cell += ln[k];
            }
            row.push_back(sheetUnesc(cell));
            row.resize(ncols);
            d.data.rows.push_back(std::move(row));
        }
        d.data.ok = true; d.data.isSelect = true;
        if (!d.name.empty()) g_datasets.push_back(std::move(d));
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

// Group the integer part with thousands separators: "1234567" -> "1,234,567".
static std::string groupThousands(const std::string &d)
{
    if (d.size() <= 3) return d;
    std::string out;
    size_t first = d.size() % 3;
    size_t i = 0;
    if (first) { out = d.substr(0, first); i = first; }
    for (; i < d.size(); i += 3) {
        if (!out.empty()) out += ',';
        out += d.substr(i, 3);
    }
    return out;
}

// Format a numeric cell per preferences. Non-numbers pass through unchanged.
static std::string formatNumber(const std::string &s)
{
    if (!looksNumeric(s)) return s;
    bool neg = (!s.empty() && s[0] == '-');
    std::string t = neg ? s.substr(1) : s;
    std::string ip, fp;
    size_t dot = t.find('.');
    if (dot == std::string::npos) ip = t;
    else { ip = t.substr(0, dot); fp = t.substr(dot + 1); }

    if (g_prefs.decimals >= 0) {                 // force a fixed number of places
        double v = atof(t.c_str());
        char buf[64];
        snprintf(buf, sizeof(buf), "%.*f", g_prefs.decimals, v);
        std::string r = buf;
        size_t d2 = r.find('.');
        ip = (d2 == std::string::npos) ? r : r.substr(0, d2);
        fp = (d2 == std::string::npos) ? "" : r.substr(d2 + 1);
    }
    if (g_prefs.thousands) ip = groupThousands(ip);

    std::string out = (neg ? "-" : "") + ip;
    if (!fp.empty()) out += "." + fp;
    return out;
}

// Apply the chosen date format to the current session (affects new queries).
static void applyDateFormat()
{
    if (g_db.isConnected() && !g_prefs.dateFmt.empty())
        g_db.execute("ALTER SESSION SET NLS_DATE_FORMAT = '" + g_prefs.dateFmt + "'");
}

static const char *kDateFormats[] = {
    "YYYY-MM-DD", "DD-MON-YYYY", "DD/MM/YYYY", "MM/DD/YYYY",
    "DD-MON-YY", "YYYY-MM-DD HH24:MI:SS"
};

static int g_prefThemeAtOpen = -1;     // theme active when Preferences opened (for Cancel)
static INT_PTR CALLBACK PrefsProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG: {
        for (auto fmt : kDateFormats)
            SendDlgItemMessageA(dlg, IDC_DATEFMT, CB_ADDSTRING, 0, (LPARAM)fmt);
        // select current (add if custom)
        int idx = (int)SendDlgItemMessageA(dlg, IDC_DATEFMT, CB_FINDSTRINGEXACT,
                                           (WPARAM)-1, (LPARAM)g_prefs.dateFmt.c_str());
        if (idx == CB_ERR)
            idx = (int)SendDlgItemMessageA(dlg, IDC_DATEFMT, CB_ADDSTRING, 0,
                                           (LPARAM)g_prefs.dateFmt.c_str());
        SendDlgItemMessageA(dlg, IDC_DATEFMT, CB_SETCURSEL, idx, 0);
        if (g_prefs.decimals >= 0) SetDlgItemInt(dlg, IDC_DECIMALS, g_prefs.decimals, FALSE);
        if (g_prefs.maxRows > 0) SetDlgItemInt(dlg, IDC_MAXROWS, g_prefs.maxRows, FALSE);
        else SetDlgItemTextA(dlg, IDC_MAXROWS, "");
        CheckDlgButton(dlg, IDC_THOUSANDS, g_prefs.thousands ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_PLAINIDS, g_prefs.plainIds ? BST_CHECKED : BST_UNCHECKED);
        SetDlgItemTextA(dlg, IDC_WORKSPACE, g_prefs.workspace.c_str());
        CheckDlgButton(dlg, IDC_SEMI,   g_prefs.semicolonSep ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_HILITE, g_prefs.highlight    ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_UPPER,  g_prefs.autoUpper    ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_CELLEDIT, g_prefs.cellEdit   ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_ROLLCLOSE, g_prefs.rollbackOnClose ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_AC_ENABLE, g_prefs.autoComplete ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_AC_TAB,    g_prefs.acTabAccept  ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_EXPERT,    g_prefs.expertMode   ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_FLOATMSG,  g_prefs.floatMessages ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_SHOWMSG,   g_prefs.captureOutput ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_GUTTER,    g_prefs.showGutter   ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_WHITESPACE, g_prefs.showWhitespace ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_NULLBLANK, g_prefs.nullBlank ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_DOCKCONNS, g_prefs.dockConns ? BST_CHECKED : BST_UNCHECKED);
        SetDlgItemTextA(dlg, IDC_IMP_PREFIX, g_prefs.importPrefix.c_str());
        SetDlgItemTextA(dlg, IDC_IMP_SCHEMA, g_prefs.importSchema.c_str());
        CheckDlgButton(dlg, IDC_BGIMPORT, g_prefs.bgImport ? BST_CHECKED : BST_UNCHECKED);
        SetDlgItemTextA(dlg, IDC_ORAPATH,  g_prefs.oracleClientPath.c_str());
        {
            const char *themes[] = { "Modern Light", "GitHub Light",
                                     "Dark (VS Code)", "Midnight (DPSQLStudio)",
                                     "One Dark", "Solarized Light", "Solarized Dark",
                                     "High Contrast" };
            for (auto *t : themes)
                SendDlgItemMessageA(dlg, IDC_THEME, CB_ADDSTRING, 0, (LPARAM)t);
            SendDlgItemMessageA(dlg, IDC_THEME, CB_SETCURSEL,
                                (g_prefs.theme >= 0 && g_prefs.theme < kThemeCount) ? g_prefs.theme : 0, 0);
            g_prefThemeAtOpen = g_prefs.theme;     // so Cancel can restore it
        }
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_THEME && HIWORD(wp) == CBN_SELCHANGE) {
            int th = (int)SendDlgItemMessageA(dlg, IDC_THEME, CB_GETCURSEL, 0, 0);
            if (th >= 0) { g_prefs.theme = th; applyTheme(); }   // live preview
            return TRUE;
        }
        if (LOWORD(wp) == IDC_WSBROWSE) {
            std::string f = browseForFolder(dlg);
            if (!f.empty()) SetDlgItemTextA(dlg, IDC_WORKSPACE, f.c_str());
            return TRUE;
        }
        if (LOWORD(wp) == IDC_ORABROWSE) {
            std::string f = browseForFolder(dlg, "Select the Oracle Instant Client folder (contains oci.dll)");
            if (!f.empty()) SetDlgItemTextA(dlg, IDC_ORAPATH, f.c_str());
            return TRUE;
        }
        if (LOWORD(wp) == IDOK) {
            char b[128];
            GetDlgItemTextA(dlg, IDC_DATEFMT, b, sizeof(b)); g_prefs.dateFmt = b;
            char dtxt[16];
            GetDlgItemTextA(dlg, IDC_DECIMALS, dtxt, sizeof(dtxt));
            g_prefs.decimals = (dtxt[0] == '\0') ? -1 : atoi(dtxt);
            char rtxt[16];
            GetDlgItemTextA(dlg, IDC_MAXROWS, rtxt, sizeof(rtxt));
            g_prefs.maxRows = (rtxt[0] == '\0') ? 0 : atoi(rtxt);   // blank = all rows
            if (g_prefs.maxRows < 0) g_prefs.maxRows = 0;
            g_prefs.thousands = (IsDlgButtonChecked(dlg, IDC_THOUSANDS) == BST_CHECKED);
            g_prefs.plainIds  = (IsDlgButtonChecked(dlg, IDC_PLAINIDS) == BST_CHECKED);
            char imp[128];
            GetDlgItemTextA(dlg, IDC_IMP_PREFIX, imp, sizeof(imp)); g_prefs.importPrefix = trimStr(imp);
            GetDlgItemTextA(dlg, IDC_IMP_SCHEMA, imp, sizeof(imp)); g_prefs.importSchema = trimStr(imp);
            g_prefs.bgImport = (IsDlgButtonChecked(dlg, IDC_BGIMPORT) == BST_CHECKED);
            char ws[512];
            GetDlgItemTextA(dlg, IDC_WORKSPACE, ws, sizeof(ws)); g_prefs.workspace = ws;
            char op[512];
            GetDlgItemTextA(dlg, IDC_ORAPATH, op, sizeof(op));
            if (g_prefs.oracleClientPath != op) { g_prefs.oracleClientPath = op; g_ociReady = false; }
            g_prefs.semicolonSep = (IsDlgButtonChecked(dlg, IDC_SEMI)   == BST_CHECKED);
            g_prefs.highlight    = (IsDlgButtonChecked(dlg, IDC_HILITE) == BST_CHECKED);
            g_prefs.autoUpper    = (IsDlgButtonChecked(dlg, IDC_UPPER)  == BST_CHECKED);
            g_prefs.cellEdit     = (IsDlgButtonChecked(dlg, IDC_CELLEDIT) == BST_CHECKED);
            g_prefs.rollbackOnClose = (IsDlgButtonChecked(dlg, IDC_ROLLCLOSE) == BST_CHECKED);
            g_prefs.autoComplete = (IsDlgButtonChecked(dlg, IDC_AC_ENABLE) == BST_CHECKED);
            g_prefs.acTabAccept  = (IsDlgButtonChecked(dlg, IDC_AC_TAB) == BST_CHECKED);
            g_prefs.expertMode   = (IsDlgButtonChecked(dlg, IDC_EXPERT) == BST_CHECKED);
            bool wantFloat = (IsDlgButtonChecked(dlg, IDC_FLOATMSG) == BST_CHECKED);
            g_prefs.floatMessages = wantFloat;
            g_prefs.captureOutput = (IsDlgButtonChecked(dlg, IDC_SHOWMSG) == BST_CHECKED);
            if (g_prefs.captureOutput) enableDbmsOutput();
            g_prefs.showGutter = (IsDlgButtonChecked(dlg, IDC_GUTTER) == BST_CHECKED);
            g_prefs.showWhitespace = (IsDlgButtonChecked(dlg, IDC_WHITESPACE) == BST_CHECKED);
            g_prefs.nullBlank = (IsDlgButtonChecked(dlg, IDC_NULLBLANK) == BST_CHECKED);
            g_prefs.dockConns = (IsDlgButtonChecked(dlg, IDC_DOCKCONNS) == BST_CHECKED);
            rebuildConnMenu();                 // (re)populate the docked list
            if (g_hMain) layout(g_hMain);      // show/hide the panel
            if (g_lastResult.columns.size()) showResult(g_lastResult);   // re-render NULLs
            if (g_hEdit) InvalidateRect(g_hEdit, nullptr, TRUE);   // repaint to add/clear markers
            int th = (int)SendDlgItemMessageA(dlg, IDC_THEME, CB_GETCURSEL, 0, 0);
            if (th >= 0) g_prefs.theme = th;
            if (!g_prefs.workspace.empty()) {        // ensure subfolders exist
                CreateDirectoryA(g_prefs.workspace.c_str(), nullptr);
                CreateDirectoryA((g_prefs.workspace + "\\config").c_str(), nullptr);
                CreateDirectoryA((g_prefs.workspace + "\\sql").c_str(), nullptr);
                CreateDirectoryA((g_prefs.workspace + "\\sheets").c_str(), nullptr);
                CreateDirectoryA((g_prefs.workspace + "\\templates").c_str(), nullptr);
                persistAllSheets();          // write any in-memory sheets to the new location
            }
            savePrefs();
            applyTheme();
            syncMessagesPane();      // apply show/hide + dock/float consistently
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) {
            if (g_prefThemeAtOpen >= 0 && g_prefs.theme != g_prefThemeAtOpen) {
                g_prefs.theme = g_prefThemeAtOpen;     // undo any live preview
                applyTheme();
            }
            EndDialog(dlg, IDCANCEL); return TRUE;
        }
        break;
    }
    return FALSE;
}

static void doPrefs(HWND hwnd)
{
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE);
    if (DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_PREFS), hwnd, PrefsProc) != IDOK)
        return;
    applyDateFormat();                 // for subsequent queries
    if (g_prefs.highlight) applySyntax(g_hEdit);
    if (!g_lastResult.columns.empty()) // re-render current grid with new formatting
        showResult(g_lastResult);
}

// Open a "choose folder" dialog and return the picked path ("" if cancelled).
static std::string browseForFolder(HWND owner, const char *title)
{
    char path[MAX_PATH] = {0};
    BROWSEINFOA bi; ZeroMemory(&bi, sizeof(bi));
    bi.hwndOwner = owner;
    bi.lpszTitle = title;
    bi.ulFlags   = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    LPITEMIDLIST pidl = SHBrowseForFolderA(&bi);
    if (!pidl) return "";
    SHGetPathFromIDListA(pidl, path);
    CoTaskMemFree(pidl);
    return path;
}

// Fill the dialog fields from a saved profile.
static void loadProfileToDlg(HWND dlg, const SavedConn &c)
{
    SetDlgItemTextA(dlg, IDC_WALLET,   c.wallet.c_str());
    SetDlgItemTextA(dlg, IDC_SERVICE,  c.service.c_str());
    SetDlgItemTextA(dlg, IDC_USER,     c.user.c_str());
    SetDlgItemTextA(dlg, IDC_PASSWORD, c.password.c_str());
    SetDlgItemTextA(dlg, IDC_HOST,     c.host.c_str());
    CheckDlgButton(dlg, IDC_SAVEPWD, c.savePwd ? BST_CHECKED : BST_UNCHECKED);
    if (c.port) SetDlgItemInt(dlg, IDC_PORT, c.port, FALSE);
    else        SetDlgItemTextA(dlg, IDC_PORT, "");
}

// Read the dialog fields into a profile struct.
static SavedConn readDlg(HWND dlg)
{
    SavedConn c; char b[512];
    GetDlgItemTextA(dlg, IDC_PROFILES, b, sizeof(b)); c.name     = b;
    GetDlgItemTextA(dlg, IDC_WALLET,   b, sizeof(b)); c.wallet   = b;
    GetDlgItemTextA(dlg, IDC_SERVICE,  b, sizeof(b)); c.service  = b;
    GetDlgItemTextA(dlg, IDC_USER,     b, sizeof(b)); c.user     = b;
    GetDlgItemTextA(dlg, IDC_PASSWORD, b, sizeof(b)); c.password = b;
    GetDlgItemTextA(dlg, IDC_HOST,     b, sizeof(b)); c.host     = b;
    c.port = (int)GetDlgItemInt(dlg, IDC_PORT, nullptr, FALSE);
    c.savePwd = (IsDlgButtonChecked(dlg, IDC_SAVEPWD) == BST_CHECKED);
    return c;
}

static void refreshProfileCombo(HWND dlg, const char *select)
{
    SendDlgItemMessageA(dlg, IDC_PROFILES, CB_RESETCONTENT, 0, 0);
    for (const auto &c : g_conns)
        SendDlgItemMessageA(dlg, IDC_PROFILES, CB_ADDSTRING, 0, (LPARAM)c.name.c_str());
    if (select) SetDlgItemTextA(dlg, IDC_PROFILES, select);
}

static INT_PTR CALLBACK ConnectProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG:
        loadConns();
        refreshProfileCombo(dlg, nullptr);
        g_pwdShown = false;
        SetDlgItemTextA(dlg, IDC_SHOWPWD, "Show");
        // Pre-fill from the current defaults.
        SetDlgItemTextA(dlg, IDC_WALLET,  g_conn.walletDir.c_str());
        SetDlgItemTextA(dlg, IDC_SERVICE, g_conn.service.c_str());
        SetDlgItemTextA(dlg, IDC_USER,    g_conn.user.c_str());
        SetDlgItemTextA(dlg, IDC_HOST,    g_conn.host.c_str());
        if (g_conn.port) SetDlgItemInt(dlg, IDC_PORT, g_conn.port, FALSE);
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_PROFILES && HIWORD(wp) == CBN_SELCHANGE) {
            int i = (int)SendDlgItemMessageA(dlg, IDC_PROFILES, CB_GETCURSEL, 0, 0);
            if (i >= 0 && i < (int)g_conns.size()) {
                loadProfileToDlg(dlg, g_conns[i]);
                SetDlgItemTextA(dlg, IDC_PROFILES, g_conns[i].name.c_str());
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_SHOWPWD) {
            g_pwdShown = !g_pwdShown;
            SendDlgItemMessageA(dlg, IDC_PASSWORD, EM_SETPASSWORDCHAR,
                                g_pwdShown ? 0 : (WPARAM)'*', 0);
            SetDlgItemTextA(dlg, IDC_SHOWPWD, g_pwdShown ? "Hide" : "Show");
            InvalidateRect(GetDlgItem(dlg, IDC_PASSWORD), nullptr, TRUE);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_BROWSE) {
            std::string f = browseForFolder(dlg);
            if (!f.empty()) SetDlgItemTextA(dlg, IDC_WALLET, f.c_str());
            return TRUE;
        }
        if (LOWORD(wp) == IDC_SAVE) {
            SavedConn c = readDlg(dlg);
            if (c.name.empty()) {
                MessageBoxA(dlg, "Type a name for this connection (in the Saved box) first.",
                            "Save connection", MB_ICONINFORMATION);
                return TRUE;
            }
            bool found = false;
            for (auto &e : g_conns) if (e.name == c.name) { e = c; found = true; break; }
            if (!found) g_conns.push_back(c);
            saveConns();
            refreshProfileCombo(dlg, c.name.c_str());
            MessageBoxA(dlg, "Connection saved.", "DPSQLStudio", MB_ICONINFORMATION);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_DELETE) {
            char nm[256]; GetDlgItemTextA(dlg, IDC_PROFILES, nm, sizeof(nm));
            for (auto it = g_conns.begin(); it != g_conns.end(); ++it)
                if (it->name == nm) { g_conns.erase(it); break; }
            saveConns();
            refreshProfileCombo(dlg, "");
            return TRUE;
        }
        if (LOWORD(wp) == IDOK) {
            char b[512];
            GetDlgItemTextA(dlg, IDC_WALLET,  b, sizeof(b)); g_conn.walletDir = b;
            GetDlgItemTextA(dlg, IDC_SERVICE, b, sizeof(b)); g_conn.service   = b;
            GetDlgItemTextA(dlg, IDC_USER,    b, sizeof(b)); g_conn.user      = b;
            GetDlgItemTextA(dlg, IDC_PASSWORD,b, sizeof(b)); g_conn.password  = b;
            GetDlgItemTextA(dlg, IDC_HOST,    b, sizeof(b)); g_conn.host      = b;
            g_conn.port = (int)GetDlgItemInt(dlg, IDC_PORT, nullptr, FALSE);
            // Use the Service field as a TNS alias when a wallet/TNS folder is
            // set, or when no host was given (system tnsnames.ora). Otherwise
            // leave it blank so we connect by EZCONNECT (host:port/service).
            if (!g_conn.walletDir.empty() || g_conn.host.empty())
                g_conn.tnsName = g_conn.service;
            else
                g_conn.tnsName.clear();
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

// ---- Oracle Instant Client (user-installed prerequisite, not bundled) ------
// If oci.dll isn't directly inside `base`, look one level down for a subfolder
// (e.g. instantclient_23_x) that contains it. Returns the folder that actually
// holds oci.dll, or "" if none found. This lets the user pick the parent folder
// by mistake and still have it work.
static std::string findOciDir(const std::string &base)
{
    if (base.empty()) return "";
    if (GetFileAttributesA((base + "\\oci.dll").c_str()) != INVALID_FILE_ATTRIBUTES)
        return base;
    WIN32_FIND_DATAA fd;
    HANDLE hf = FindFirstFileA((base + "\\*").c_str(), &fd);
    if (hf == INVALID_HANDLE_VALUE) return "";
    std::string found;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.cFileName[0] == '.') continue;
        std::string sub = base + "\\" + fd.cFileName;
        if (GetFileAttributesA((sub + "\\oci.dll").c_str()) != INVALID_FILE_ATTRIBUTES) {
            found = sub; break;
        }
    } while (FindNextFileA(hf, &fd));
    FindClose(hf);
    return found;
}
// Try to load oci.dll from the configured folder (with its sibling DLLs) or the
// normal search path (PATH). Returns true once Oracle's client is available.
static bool tryLoadOci()
{
    if (g_ociReady) return true;
    HMODULE h = nullptr;
    if (!g_prefs.oracleClientPath.empty()) {
        std::string dir = findOciDir(g_prefs.oracleClientPath);  // accept a parent folder too
        if (!dir.empty()) {
            if (dir != g_prefs.oracleClientPath) { g_prefs.oracleClientPath = dir; savePrefs(); }
            SetDllDirectoryA(dir.c_str());                       // for sibling DLLs
            std::string full = dir + "\\oci.dll";
            h = LoadLibraryExA(full.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        }
    }
    if (!h) h = LoadLibraryA("oci.dll");                          // PATH / app folder
    if (h) { g_ociReady = true; return true; }
    return false;
}
// Make sure the Oracle client is loaded; if not, guide the user to it. Because
// oci.dll is delay-loaded, the app runs fine until the first connect.
static bool ensureOracleClient(HWND owner)
{
    if (tryLoadOci()) return true;
    int r = MessageBoxA(owner,
        "Oracle Instant Client was not found.\n\n"
        "DPSQLStudio uses Oracle's free Instant Client (the file oci.dll) to "
        "connect to a database. It is a separate, one-time download from Oracle "
        "and is intentionally NOT bundled with this tool.\n\n"
        "Yes      -  I have it: select the Instant Client folder now\n"
        "No       -  open Oracle's Instant Client download page\n"
        "Cancel   -  not now",
        "Oracle Instant Client required", MB_YESNOCANCEL | MB_ICONINFORMATION);
    if (r == IDYES) {
        std::string folder = browseForFolder(owner,
            "Select the Instant Client folder (the one that contains oci.dll)");
        if (!folder.empty()) {
            g_prefs.oracleClientPath = folder; savePrefs();
            if (tryLoadOci()) return true;
            MessageBoxA(owner,
                "oci.dll was still not found in that folder.\n\n"
                "Pick the Instant Client folder that directly contains oci.dll "
                "(for example ...\\instantclient_23_x).",
                "Oracle Instant Client", MB_ICONWARNING);
        }
    } else if (r == IDNO) {
        ShellExecuteA(owner, "open",
            "https://www.oracle.com/database/technologies/instant-client/winx64-64-downloads.html",
            nullptr, nullptr, SW_SHOWNORMAL);
    }
    return false;
}
// Tools menu: let the user set/change the Instant Client folder proactively.
static void setOracleClientFolder(HWND owner)
{
    std::string folder = browseForFolder(owner,
        "Select the Oracle Instant Client folder (the one that contains oci.dll)");
    if (folder.empty()) return;
    g_prefs.oracleClientPath = folder; savePrefs();
    g_ociReady = false;
    if (tryLoadOci()) setStatus("Oracle Instant Client folder set and loaded.");
    else MessageBoxA(owner,
        "oci.dll was not found in that folder. Make sure you selected the "
        "Instant Client folder that directly contains oci.dll.",
        "Oracle Instant Client", MB_ICONWARNING);
}

static void doConnect(HWND hwnd)
{
    if (!ensureOracleClient(hwnd)) return;   // Instant Client is required to connect
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE);
    if (DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_CONNECT), hwnd, ConnectProc) != IDOK)
        return;

    SetCursor(LoadCursor(nullptr, IDC_WAIT));
    bool ok = g_db.connect(g_conn);
    SetCursor(LoadCursor(nullptr, IDC_ARROW));

    if (!ok) {
        MessageBoxA(hwnd, g_db.lastError().c_str(), "Connection failed",
                    MB_ICONERROR);
        return;
    }
    applyDateFormat();          // set NLS_DATE_FORMAT per preferences
    g_db.setAutoCommit(g_prefs.autoCommit);
    if (g_prefs.captureOutput) enableDbmsOutput();
    g_uncommitted = false;
    updateTitle();
    SetWindowTextA(g_hFilter, "");
    refreshTree("");                 // lazy: categories only until user filters
    g_connSlots[g_activeSlot]->name =       // remember it for the Connections menu
        g_conn.user + "@" + (g_conn.tnsName.empty() ? g_conn.service : g_conn.tnsName);
    rebuildConnMenu();
    std::string s = "Connected: " + g_conn.user + "@" + g_conn.connectString();
    setStatus(s.c_str());
}

// Open an ADDITIONAL connection without closing the existing ones, and make it
// the active connection. On cancel/failure the freshly-added slot is removed.
static void doNewConnection(HWND hwnd)
{
    if ((int)g_connSlots.size() >= kMaxConns) {
        MessageBoxA(hwnd, "You already have the maximum number of open connections.",
                    "DPSQLStudio", MB_ICONINFORMATION);
        return;
    }
    int prev = g_activeSlot;
    ConnSlot *slot = new ConnSlot();
    g_connSlots.push_back(slot);
    g_activeSlot = (int)g_connSlots.size() - 1;   // dialog/connect target = the new slot

    doConnect(hwnd);                              // prompts, connects the active (new) slot

    if (g_db.isConnected())
        return;                                   // doConnect already named it + refreshed UI

    // Cancelled or failed: drop the new slot and restore the previous one.
    delete slot->db;
    delete slot;
    g_connSlots.pop_back();
    g_activeSlot = (prev >= 0 && prev < (int)g_connSlots.size()) ? prev : 0;
    updateTitle();
    if (g_hFilter) SetWindowTextA(g_hFilter, "");
    if (g_db.isConnected()) refreshTree("");
    else if (g_hTree) TreeView_DeleteAllItems(g_hTree);
    rebuildConnMenu();
}

// True if the text looks like a plain number (so we don't quote it).
static bool looksNumeric(const std::string &s)
{
    if (s.empty()) return false;
    bool seenDigit = false, seenDot = false;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '-' && i == 0) continue;
        if (c == '.' && !seenDot) { seenDot = true; continue; }
        if (c >= '0' && c <= '9') { seenDigit = true; continue; }
        return false;
    }
    return seenDigit;
}

// Build the text a cell drag carries: the value, text quoted, numbers bare.
static std::string buildCellValue(int item, int subItem)
{
    char value[1024] = {0};
    ListView_GetItemText(g_hList, item, subItem, value, sizeof(value));
    std::string valStr = value;
    if (looksNumeric(valStr))
        return valStr;
    std::string esc;
    for (char c : valStr) { esc += c; if (c == '\'') esc += '\''; }
    return "'" + esc + "'";
}

// Subclass procedure for the grid's HEADER control, so a header can be
// dragged into the editor (carrying just the column name) via OLE drag-drop.
static LRESULT CALLBACK HeaderProc(HWND hHdr, UINT msg, WPARAM wp, LPARAM lp)
{
    // Plain (no-Ctrl) interaction with a header label is fully owned here:
    //   * a click sorts the column (sortGridByColumn)
    //   * a drag moves the column to wherever it is dropped (moveColumnTo)
    // This replaces the native HEADERDRAGDROP, which was unreliable with the
    // hidden column 0 and custom dark painting. Dividers (column resize) and
    // Ctrl+drag still runs the OLE name-drag; a plain drag dropped on the editor
    // now inserts the column name too (see WM_LBUTTONUP), no Ctrl required.
    static bool s_maybeDrag = false, s_dragging = false;
    static int  s_srcCol = -1;
    static POINT s_downPt = { 0, 0 };

    // Right-click a header -> the same column-actions menu as right-clicking a
    // cell (sort / move left / move right / statistics), targeting that column.
    if (msg == WM_RBUTTONUP) {
        HDHITTESTINFO ht; ZeroMemory(&ht, sizeof(ht));
        ht.pt.x = (short)LOWORD(lp); ht.pt.y = (short)HIWORD(lp);
        SendMessageA(hHdr, HDM_HITTEST, 0, (LPARAM)&ht);
        if (ht.iItem >= 1 && !g_lastResult.columns.empty()) {
            g_ctxCol = ht.iItem - 1;     // data column behind the hidden col 0
            g_ctxRow = -1;               // header click is column-only (no specific row)
            POINT pt; GetCursorPos(&pt);
            HMENU m = CreatePopupMenu();
            AppendMenuA(m, MF_STRING, ID_COL_SORTA, "Sort ascending");
            AppendMenuA(m, MF_STRING, ID_COL_SORTD, "Sort descending");
            AppendMenuA(m, MF_SEPARATOR, 0, nullptr);
            AppendMenuA(m, MF_STRING, ID_COL_LEFT,  "Move column left");
            AppendMenuA(m, MF_STRING, ID_COL_RIGHT, "Move column right");
            AppendMenuA(m, MF_SEPARATOR, 0, nullptr);
            AppendMenuA(m, MF_STRING, ID_COL_STATS, "Column statistics...");
            TrackPopupMenu(m, TPM_RIGHTBUTTON, pt.x, pt.y, 0, g_hMain, nullptr);
            DestroyMenu(m);
            return 0;
        }
    }
    // No-Ctrl interaction with a header label is fully owned here:
    //   * a click sorts the column
    //   * a drag past a small threshold starts the SAME OLE name-drag that
    //     Ctrl+drag uses, so dropping on the editor inserts the column name
    //     with or without Ctrl. (Reorder-by-drag now lives in the right-click
    //     menu: "Move column left / right".)
    if (msg == WM_LBUTTONDOWN && !(GetKeyState(VK_CONTROL) & 0x8000)) {
        HDHITTESTINFO ht; ZeroMemory(&ht, sizeof(ht));
        ht.pt.x = (short)LOWORD(lp); ht.pt.y = (short)HIWORD(lp);
        SendMessageA(hHdr, HDM_HITTEST, 0, (LPARAM)&ht);
        if (ht.iItem >= 1 && !(ht.flags & (HHT_ONDIVIDER | HHT_ONDIVOPEN))) {
            s_maybeDrag = true; s_dragging = false; s_srcCol = ht.iItem;
            s_downPt.x = ht.pt.x; s_downPt.y = ht.pt.y;
            SetCapture(hHdr);
            return 0;                                  // we own click-sort + drag-to-insert
        }
        // on a divider (resize) or the hidden column -> fall through to native
    } else if (msg == WM_MOUSEMOVE && s_maybeDrag && (wp & MK_LBUTTON)) {
        int dx = (short)LOWORD(lp) - s_downPt.x, dy = (short)HIWORD(lp) - s_downPt.y;
        if (!s_dragging && (dx * dx + dy * dy) > 16) {    // moved > ~4px -> start name-drag
            int src = s_srcCol;
            s_maybeDrag = false; s_dragging = false; s_srcCol = -1;
            ReleaseCapture();
            char colName[128] = {0};
            LVCOLUMNA col; ZeroMemory(&col, sizeof(col));
            col.mask = LVCF_TEXT; col.pszText = colName; col.cchTextMax = sizeof(colName);
            ListView_GetColumn(g_hList, src, &col);
            if (colName[0]) StartTextDrag(colName);       // OLE drag; drop on editor inserts
        }
        return 0;
    } else if (msg == WM_LBUTTONUP && s_maybeDrag) {
        ReleaseCapture();
        int src = s_srcCol;
        s_maybeDrag = s_dragging = false; s_srcCol = -1;
        if (src >= 1) sortGridByColumn(src - 1);          // plain click -> sort (skip hidden col 0)
        InvalidateRect(hHdr, nullptr, FALSE);
        return 0;
    } else if (msg == WM_CAPTURECHANGED) {
        s_maybeDrag = s_dragging = false; s_srcCol = -1;
    }
    // Dark-theme custom header paint (no native drag image to preserve anymore).
    if (g_theme.dark && msg == WM_ERASEBKGND) return 1;
    if (g_theme.dark && msg == WM_PAINT) {
        PAINTSTRUCT ps; HDC dc = BeginPaint(hHdr, &ps);
        RECT full; GetClientRect(hHdr, &full);
        HBRUSH bg = CreateSolidBrush(g_theme.ctlBg);
        FillRect(dc, &full, bg); DeleteObject(bg);
        int n = (int)SendMessageA(hHdr, HDM_GETITEMCOUNT, 0, 0);
        HFONT f = (HFONT)SendMessageA(hHdr, WM_GETFONT, 0, 0);
        HFONT of = (HFONT)SelectObject(dc, f ? f : (HFONT)GetStockObject(DEFAULT_GUI_FONT));
        SetBkMode(dc, TRANSPARENT);
        HPEN pen = CreatePen(PS_SOLID, 1, RGB(70, 70, 70));
        HPEN op = (HPEN)SelectObject(dc, pen);
        for (int i = 0; i < n; ++i) {
            RECT r; if (!Header_GetItemRect(hHdr, i, &r)) continue;
            char txt[256]; txt[0] = 0;
            HDITEMA hd; ZeroMemory(&hd, sizeof(hd));
            hd.mask = HDI_TEXT | HDI_FORMAT; hd.pszText = txt; hd.cchTextMax = 255;
            SendMessageA(hHdr, HDM_GETITEMA, i, (LPARAM)&hd);
            UINT just = (hd.fmt & HDF_RIGHT) ? DT_RIGHT : (hd.fmt & HDF_CENTER) ? DT_CENTER : DT_LEFT;
            SetTextColor(dc, g_theme.text);
            RECT tr = r; tr.left += 6; tr.right -= 16;
            DrawTextA(dc, txt, -1, &tr, just | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            if (hd.fmt & (HDF_SORTUP | HDF_SORTDOWN)) {     // sort arrow in accent colour
                int cx = r.right - 11, cy = (r.top + r.bottom) / 2;
                POINT a[3];
                if (hd.fmt & HDF_SORTUP) { a[0] = {cx-4,cy+2}; a[1] = {cx+4,cy+2}; a[2] = {cx,cy-3}; }
                else                     { a[0] = {cx-4,cy-2}; a[1] = {cx+4,cy-2}; a[2] = {cx,cy+3}; }
                HBRUSH ab = CreateSolidBrush(g_theme.accent);
                HPEN ap = CreatePen(PS_SOLID, 1, g_theme.accent);
                HBRUSH oab = (HBRUSH)SelectObject(dc, ab); HPEN oap = (HPEN)SelectObject(dc, ap);
                Polygon(dc, a, 3);
                SelectObject(dc, oab); SelectObject(dc, oap);
                DeleteObject(ab); DeleteObject(ap);
            }
            MoveToEx(dc, r.right - 1, r.top + 2, nullptr); LineTo(dc, r.right - 1, r.bottom - 2);
        }
        MoveToEx(dc, full.left, full.bottom - 1, nullptr); LineTo(dc, full.right, full.bottom - 1);
        SelectObject(dc, op); DeleteObject(pen);
        SelectObject(dc, of);
        EndPaint(hHdr, &ps);
        return 0;
    }
    // Ctrl + click-drag a header body drags the column NAME into the editor.
    // Without Ctrl we let the native header run, so a plain click sorts
    // (LVN_COLUMNCLICK) and a plain drag re-orders columns (HEADERDRAGDROP).
    if (msg == WM_LBUTTONDOWN && (GetKeyState(VK_CONTROL) & 0x8000)) {
        HDHITTESTINFO ht; ZeroMemory(&ht, sizeof(ht));
        ht.pt.x = (short)LOWORD(lp);
        ht.pt.y = (short)HIWORD(lp);
        SendMessageA(hHdr, HDM_HITTEST, 0, (LPARAM)&ht);
        if (ht.iItem >= 0 && !(ht.flags & (HHT_ONDIVIDER | HHT_ONDIVOPEN))) {
            char colName[128] = {0};
            LVCOLUMNA col; ZeroMemory(&col, sizeof(col));
            col.mask = LVCF_TEXT; col.pszText = colName; col.cchTextMax = sizeof(colName);
            ListView_GetColumn(g_hList, ht.iItem, &col);
            StartTextDrag(colName);     // runs the OLE drag loop
            return 0;
        }
    }
    return CallWindowProcA(g_hdrOldProc, hHdr, msg, wp, lp);
}

// Apply a per-line transform to lines [r0..r1] as ONE undoable edit. Reading and
// rewriting the whole block in a single EM_REPLACESEL means Ctrl+Z reverses the
// entire column operation at once (instead of one line per undo).
template <class Fn>
static void columnApply(int r0, int r1, Fn transform)
{
    if (!g_hEdit || r1 < r0) return;
    // Operate on LOGICAL lines taken from the full text -- never EM_GETLINECOUNT /
    // EM_LINEINDEX / EM_GETLINE. With Word Wrap ON those APIs count *wrapped*
    // display lines, so a column op would (1) insert at column N of each wrap
    // SEGMENT -- landing mid-token at a different logical column on every segment --
    // and (2) rejoin segments with hard "\r\n", turning soft wraps into real line
    // breaks and inflating the line count. Splitting the real text on '\n' makes the
    // operation identical and correct whether wrap is on or off.
    std::string all = editorText();                 // logical text, lines joined by \r\n
    std::vector<std::pair<size_t, size_t>> lineSpan; // byte [start,end) of each line's content (no break)
    {
        size_t n = all.size(), ls = 0;
        for (size_t i = 0; i <= n; ++i) {
            if (i == n || all[i] == '\n') {
                size_t ce = i;
                if (ce > ls && all[ce - 1] == '\r') --ce;   // drop the \r of a \r\n pair
                lineSpan.push_back(std::make_pair(ls, ce));
                ls = i + 1;
                if (i == n) break;
            }
        }
    }
    int totalLines = (int)lineSpan.size();
    if (totalLines == 0) return;
    if (r0 < 0) r0 = 0;
    if (r1 > totalLines - 1) r1 = totalLines - 1;       // clamp to LOGICAL line count
    if (r1 < r0) return;

    std::string out;                                    // rebuilt block for lines r0..r1
    for (int line = r0; line <= r1; ++line) {
        out += transform(all.substr(lineSpan[line].first,
                                    lineSpan[line].second - lineSpan[line].first));
        if (line < r1) out += "\r\n";
    }
    // Replace [start of line r0 .. end of line r1's content) in CONTROL coordinates
    // (EM_SETSEL counts each line break as one char, so map byte offsets via byteToCtrl).
    int cStart = (int)byteToCtrl(all, lineSpan[r0].first);
    int cEnd   = (int)byteToCtrl(all, lineSpan[r1].second);

    SendMessageA(g_hEdit, WM_SETREDRAW, FALSE, 0);
    SendMessageA(g_hEdit, EM_SETSEL, cStart, cEnd);
    SendMessageA(g_hEdit, EM_REPLACESEL, TRUE, (LPARAM)out.c_str());   // single undo step
    SendMessageA(g_hEdit, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(g_hEdit, nullptr, TRUE);
    if (g_prefs.highlight) applySyntax(g_hEdit);
}

// Expand every tab in 'line' to spaces, so that a byte offset equals the exact
// on-screen column. A tab advances to the next multiple of 'tw'. Doing the column ops
// in this fully-expanded space removes ALL dependence on how RichEdit happens to
// render tabs (which we could not measure reliably), so "column 80" means column 80
// on every line no matter how deeply it is indented.
static std::string expandTabs(const std::string &line, int tw)
{
    if (tw < 1) tw = 1;
    std::string o;
    int col = 0;
    for (char ch : line) {
        if (ch == '\t') { int n = tw - (col % tw); o.append((size_t)n, ' '); col += n; }
        else            { o += ch; ++col; }
    }
    return o;
}

// Byte length of the leading run of spaces/tabs (the line's indentation).
static size_t leadingWsLen(const std::string &line)
{
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    return i;
}

// Run a per-line transform in TAB-EXPANDED space (byte == on-screen column), then put
// the line's ORIGINAL leading tabs back so the file keeps its tab style and the diff
// stays minimal. The column ops act far to the right of the indentation, so the
// expanded leading whitespace is untouched and can be swapped back for the original
// tabs verbatim. 'tw' is the user-configured spaces-per-tab. If the op did disturb the
// indentation (e.g. a delete starting at column 0), the line is simply left expanded,
// which is safe (no corruption) -- we never blindly re-tabify interior text.
template <class Fn>
static void columnApplyExpanded(int r0, int r1, int tw, Fn fn)
{
    if (tw < 1) tw = 1;
    columnApply(r0, r1, [&](std::string line) -> std::string {
        std::string lead = line.substr(0, leadingWsLen(line));   // original indentation
        std::string out  = fn(expandTabs(line, tw));             // operate in column space
        std::string leadSp = expandTabs(lead, tw);               // its space-expansion
        if (out.size() >= leadSp.size() &&
            out.compare(0, leadSp.size(), leadSp) == 0)          // indentation intact?
            out = lead + out.substr(leadSp.size());              // restore original tabs
        return out;
    });
}

// Insert an arbitrary STRING into every line of [r0..r1] at on-screen column 'col'
// (0-based), padding short lines with spaces so the text lands at the same column on
// every line regardless of indentation depth.
static void columnInsertString(const std::string &s, int col, int r0, int r1)
{
    if (s.empty() || r1 < r0) return;
    if (col < 0) col = 0;
    columnApplyExpanded(r0, r1, g_prefs.tabWidth, [&](std::string line) -> std::string {
        if ((int)line.size() < col) line.append((size_t)col - line.size(), ' ');  // pad short lines
        line.insert((size_t)col, s);
        return line;
    });
}

// Delete the characters between on-screen columns [c0, c1) on every line in [r0, r1].
// Lines that end before c0 are left untouched; a line that ends before c1 is trimmed
// to its end. Columns and rows are 0-based.
static void columnDeleteRange(int c0, int c1, int r0, int r1)
{
    if (!g_hEdit || c1 <= c0 || r1 < r0) return;
    if (c0 < 0) c0 = 0;
    columnApplyExpanded(r0, r1, g_prefs.tabWidth, [&](std::string line) -> std::string {
        int len = (int)line.size();
        if (c0 >= len) return line;                     // nothing on this line in range
        int end = (c1 < len) ? c1 : len;
        line.erase((size_t)c0, (size_t)(end - c0));
        return line;
    });
}

// On each line in [r0, r1], delete the FIRST occurrence of `what` at or after on-screen
// column c0. Lines without a match are left untouched. Used by the column dialog's
// Delete mode when the user typed specific characters to remove.
static void columnDeleteText(const std::string &what, int c0, int r0, int r1)
{
    if (!g_hEdit || what.empty() || r1 < r0) return;
    if (c0 < 0) c0 = 0;
    columnApplyExpanded(r0, r1, g_prefs.tabWidth, [&](std::string line) -> std::string {
        if (c0 > (int)line.size()) return line;
        size_t pos = line.find(what, (size_t)c0);
        if (pos != std::string::npos) line.erase(pos, what.size());
        return line;
    });
}

// Expand the "\t" escape into a real tab (the single-line Text field can't hold one).
static std::string unescapeTabs(const std::string &s)
{
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size() && s[i + 1] == 't') { o += '\t'; ++i; }
        else o += s[i];
    }
    return o;
}

// Multi-line column insert/delete dialog: pick a line range and column range,
// then either insert text at the start column or delete the column block, on
// every line in the range. Apply keeps the dialog open for repeated edits.
static INT_PTR CALLBACK ColEditProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG: {
        DWORD a = 0, b = 0; SendMessageA(g_hEdit, EM_GETSEL, (WPARAM)&a, (LPARAM)&b);
        int l0, l1, col;
        if (a != b) {                                   // use the selection's span
            l0  = (int)SendMessageA(g_hEdit, EM_EXLINEFROMCHAR, 0, (LPARAM)a);
            l1  = (int)SendMessageA(g_hEdit, EM_EXLINEFROMCHAR, 0, (LPARAM)b);
            int li0 = (int)SendMessageA(g_hEdit, EM_LINEINDEX, l0, 0);
            col = (int)a - li0; if (col < 0) col = 0;
        } else {                                        // no selection -> start at the caret
            l0 = l1 = (int)SendMessageA(g_hEdit, EM_EXLINEFROMCHAR, 0, (LPARAM)a);
            int li0 = (int)SendMessageA(g_hEdit, EM_LINEINDEX, l0, 0);
            col = (int)a - li0; if (col < 0) col = 0;
        }
        SetDlgItemInt(dlg, IDC_CE_FROMLINE, l0 + 1, FALSE);
        SetDlgItemInt(dlg, IDC_CE_TOLINE,   l1 + 1, FALSE);
        SetDlgItemInt(dlg, IDC_CE_FROMCOL,  col + 1, FALSE);
        SetDlgItemInt(dlg, IDC_CE_TOCOL,    col + 1, FALSE);
        SetDlgItemInt(dlg, IDC_CE_TABW,     g_prefs.tabWidth, FALSE);   // spaces-per-tab for alignment
        CheckRadioButton(dlg, IDC_CE_RB_INS, IDC_CE_RB_DEL, IDC_CE_RB_INS);
        EnableWindow(GetDlgItem(dlg, IDC_CE_TOCOL), FALSE);   // Insert auto-fills To column from Text
        SetFocus(GetDlgItem(dlg, IDC_CE_TEXT));
        return FALSE;
    }
    case WM_COMMAND:
        if ((LOWORD(wp) == IDC_CE_RB_INS || LOWORD(wp) == IDC_CE_RB_DEL) && HIWORD(wp) == BN_CLICKED) {
            bool ins = (LOWORD(wp) == IDC_CE_RB_INS);
            EnableWindow(GetDlgItem(dlg, IDC_CE_TOCOL), !ins);   // only column-delete uses To column
            if (ins) {                                           // refresh from current Text
                char tb[1024] = {0}; GetDlgItemTextA(dlg, IDC_CE_TEXT, tb, sizeof(tb));
                std::string t = unescapeTabs(tb);
                BOOL ok = FALSE; int fc = (int)GetDlgItemInt(dlg, IDC_CE_FROMCOL, &ok, FALSE);
                if (ok) SetDlgItemInt(dlg, IDC_CE_TOCOL, fc + (int)t.size(), FALSE);
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_CE_TEXT && HIWORD(wp) == EN_CHANGE) {
            // As characters are typed, grow 'To column' = 'From column' + length,
            // so it always reflects where the inserted text ends.
            char tb[1024] = {0}; GetDlgItemTextA(dlg, IDC_CE_TEXT, tb, sizeof(tb));
            std::string t = unescapeTabs(tb);
            BOOL ok = FALSE; int fc = (int)GetDlgItemInt(dlg, IDC_CE_FROMCOL, &ok, FALSE);
            if (ok) SetDlgItemInt(dlg, IDC_CE_TOCOL, fc + (int)t.size(), FALSE);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_CE_APPLY) {
            BOOL ok = FALSE;
            int fl = (int)GetDlgItemInt(dlg, IDC_CE_FROMLINE, &ok, FALSE);
            int tl = (int)GetDlgItemInt(dlg, IDC_CE_TOLINE,   &ok, FALSE);
            int fc = (int)GetDlgItemInt(dlg, IDC_CE_FROMCOL,  &ok, FALSE);
            int tc = (int)GetDlgItemInt(dlg, IDC_CE_TOCOL,    &ok, FALSE);
            int total = (int)SendMessageA(g_hEdit, EM_GETLINECOUNT, 0, 0);
            int r0 = fl - 1, r1 = tl - 1;
            if (r0 < 0) r0 = 0;
            if (r1 > total - 1) r1 = total - 1;
            if (r1 < r0) { MessageBoxA(dlg, "'To line' must be >= 'From line'.", "Column edit", MB_OK | MB_ICONWARNING); return TRUE; }
            int tw = (int)GetDlgItemInt(dlg, IDC_CE_TABW, &ok, FALSE);   // tab->space width for alignment
            if (!ok || tw < 1) tw = 1;
            if (tw > 16) tw = 16;
            if (tw != g_prefs.tabWidth) { g_prefs.tabWidth = tw; savePrefs(); }   // remember the choice
            SetDlgItemInt(dlg, IDC_CE_TABW, tw, FALSE);
            char tb[1024] = {0}; GetDlgItemTextA(dlg, IDC_CE_TEXT, tb, sizeof(tb));
            std::string text = unescapeTabs(tb);
            int c0 = fc - 1; if (c0 < 0) c0 = 0;
            bool del = (IsDlgButtonChecked(dlg, IDC_CE_RB_DEL) == BST_CHECKED);
            if (del) {
                if (text.empty()) {                      // no text -> delete the whole column block
                    int c1 = tc - 1;
                    if (c1 <= c0) { MessageBoxA(dlg, "To delete columns, 'To column' must be greater than 'From column' -- or type the exact text to delete instead.", "Column edit", MB_OK | MB_ICONWARNING); return TRUE; }
                    columnDeleteRange(c0, c1, r0, r1);
                    setStatus(("Deleted columns on " + std::to_string(r1 - r0 + 1) + " lines.").c_str());
                } else {                                 // text given -> delete just those characters
                    columnDeleteText(text, c0, r0, r1);
                    setStatus(("Deleted text on lines " + std::to_string(r0 + 1) + "-" + std::to_string(r1 + 1) + ".").c_str());
                }
            } else {
                if (text.empty()) { MessageBoxA(dlg, "Type the text to insert.", "Column edit", MB_OK | MB_ICONINFORMATION); return TRUE; }
                columnInsertString(text, c0, r0, r1);
                if (g_prefs.highlight) applySyntax(g_hEdit);
                setStatus(("Inserted on " + std::to_string(r1 - r0 + 1) + " lines.").c_str());
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

// Reached from Alt+C, the editor right-click menu, and Edit > Insert in Column.
// Opens the multi-line column insert/delete dialog, seeded from the current
// selection (or the whole file when nothing is selected).
static void doColumnInsert()
{
    if (!g_hEdit) return;
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(g_hMain, GWLP_HINSTANCE);
    DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_COLEDIT), g_hMain, ColEditProc);
    setStatus("Ready");
}

// Editor subclass: Alt+drag selects a vertical block; a keypress fills it.
// Overlay whitespace markers (dim middle-dot for spaces, guillemet for tabs) on
// the editor's visible lines. Drawn after the control paints its text. Works in
// the control's own (CR-only) coordinates via EM_LINEINDEX/EM_POSFROMCHAR, so no
// CRLF offset issue. Limited to visible lines for speed.
static void drawWhitespace(HWND edit)
{
    if (!g_prefs.showWhitespace) return;
    HDC dc = GetDC(edit);
    if (!dc) return;
    RECT rc; GetClientRect(edit, &rc);
    HFONT f = (HFONT)SendMessageA(edit, WM_GETFONT, 0, 0);
    HFONT of = (HFONT)SelectObject(dc, f ? f : (HFONT)GetStockObject(DEFAULT_GUI_FONT));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, g_theme.dark ? RGB(120, 120, 120) : RGB(170, 170, 170));
    SIZE csz = { 8, 0 }; GetTextExtentPoint32A(dc, "0", 1, &csz);
    int charW = csz.cx > 0 ? csz.cx : 8;        // mono cell width, for placing the EOL marker
    int first = (int)SendMessageA(edit, EM_GETFIRSTVISIBLELINE, 0, 0);
    int total = (int)SendMessageA(edit, EM_GETLINECOUNT, 0, 0);
    const char dot = (char)0xB7;     // middle dot - space
    const char tab = (char)0xBB;     // >> - tab
    const char nl  = (char)0xB6;     // pilcrow - line break
    for (int line = first; line < total; ++line) {
        int ls = (int)SendMessageA(edit, EM_LINEINDEX, line, 0);
        if (ls < 0) break;
        POINTL p0; SendMessageA(edit, EM_POSFROMCHAR, (WPARAM)&p0, (LPARAM)ls);
        if (p0.y > rc.bottom) break;                       // past the visible area
        char lbuf[2048]; *(WORD *)lbuf = (WORD)(sizeof(lbuf) - 1);
        int len = (int)SendMessageA(edit, EM_GETLINE, line, (LPARAM)lbuf);
        if (len >= (int)sizeof(lbuf)) len = sizeof(lbuf) - 1;
        for (int j = 0; j < len; ++j) {
            char c = lbuf[j];
            if (c != ' ' && c != '\t') continue;
            POINTL pp; SendMessageA(edit, EM_POSFROMCHAR, (WPARAM)&pp, (LPARAM)(ls + j));
            if (pp.y > rc.bottom + 2) continue;
            char m = (c == ' ') ? dot : tab;
            TextOutA(dc, pp.x, pp.y, &m, 1);
        }
        if (line < total - 1) {                            // mark the line break itself
            POINTL pe;
            if (len > 0) {                                 // just past the last character
                SendMessageA(edit, EM_POSFROMCHAR, (WPARAM)&pe, (LPARAM)(ls + len - 1));
                pe.x += charW;
            } else {                                       // empty line: at the line start
                SendMessageA(edit, EM_POSFROMCHAR, (WPARAM)&pe, (LPARAM)ls);
            }
            if (pe.y <= rc.bottom + 2) TextOutA(dc, pe.x, pe.y, &nl, 1);
        }
    }
    SelectObject(dc, of);
    ReleaseDC(edit, dc);
}

static LRESULT CALLBACK EditProc(HWND hEd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CONTEXTMENU: {
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (pt.x == -1 && pt.y == -1) {              // keyboard (Shift+F10)
            RECT rc; GetWindowRect(hEd, &rc); pt.x = rc.left + 24; pt.y = rc.top + 24;
        }
        DWORD ss = 0, se = 0; SendMessageA(hEd, EM_GETSEL, (WPARAM)&ss, (LPARAM)&se);
        UINT noSel = (ss == se) ? MF_GRAYED : 0;
        HMENU m = CreatePopupMenu();
        UINT canUndo = SendMessageA(hEd, EM_CANUNDO, 0, 0) ? 0 : MF_GRAYED;
        UINT canRedo = SendMessageA(hEd, EM_CANREDO, 0, 0) ? 0 : MF_GRAYED;
        AppendMenuA(m, MF_STRING | canUndo, 10, "Undo\tCtrl+Z");
        AppendMenuA(m, MF_STRING | canRedo, 11, "Redo\tCtrl+Y");
        AppendMenuA(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuA(m, MF_STRING | noSel, 1, "Cut\tCtrl+X");
        AppendMenuA(m, MF_STRING | noSel, 2, "Copy\tCtrl+C");
        AppendMenuA(m, MF_STRING,         3, "Paste\tCtrl+V");
        AppendMenuA(m, MF_STRING,         4, "Select All\tCtrl+A");
        AppendMenuA(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuA(m, MF_STRING,         8, "Insert in column (all lines)...\tAlt+C");
        AppendMenuA(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuA(m, MF_STRING,         5, "Format");   // uses last-chosen language
        HMENU fm = CreatePopupMenu();
        AppendMenuA(fm, MF_STRING, 100, "SQL");
        AppendMenuA(fm, MF_STRING, 101, "PL/SQL");
        AppendMenuA(fm, MF_STRING, 102, "C");
        AppendMenuA(fm, MF_STRING, 103, "C++");
        AppendMenuA(fm, MF_STRING, 104, "Java");
        AppendMenuA(fm, MF_STRING, 105, "Perl");
        AppendMenuA(fm, MF_STRING, 106, "Python");
        AppendMenuA(fm, MF_STRING, 107, "JSON");
        AppendMenuA(fm, MF_STRING, 108, "XML");
        AppendMenuA(m, MF_POPUP, (UINT_PTR)fm, "Format as");
        AppendMenuA(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuA(m, MF_STRING,         6, "Commit");
        AppendMenuA(m, MF_STRING,         7, "Rollback");
        int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hEd, nullptr);
        DestroyMenu(m);
        switch (cmd) {
        case 10: SendMessageA(hEd, EM_UNDO, 0, 0); break;
        case 11: SendMessageA(hEd, EM_REDO, 0, 0); break;
        case 1: SendMessageA(hEd, WM_CUT, 0, 0); break;
        case 2: SendMessageA(hEd, WM_COPY, 0, 0); break;
        case 3: SendMessageA(hEd, WM_PASTE, 0, 0); break;
        case 4: SendMessageA(hEd, EM_SETSEL, 0, -1); break;
        case 5: PostMessageA(g_hMain, WM_COMMAND, ID_FORMAT, 0); break;
        default:
            if (cmd >= 100 && cmd <= 108) doFormatAs((fmt::Lang)(cmd - 100));
            break;
        case 6: PostMessageA(g_hMain, WM_COMMAND, ID_COMMIT, 0); break;
        case 7: PostMessageA(g_hMain, WM_COMMAND, ID_ROLLBACK, 0); break;
        case 8: doColumnInsert(); break;
        }
        return 0;
    }
    case WM_MOUSEWHEEL:
        if (GetKeyState(VK_CONTROL) & 0x8000) {        // Ctrl + wheel -> zoom
            short delta = (short)HIWORD(wp);
            g_prefs.editFontPx += (delta > 0) ? 1 : -1;
            applyEditorFont();
            if (g_prefs.charCount) updateCharCount();
            return 0;
        }
        break;
    case WM_SYSKEYDOWN:
        if (wp == 'C') { doColumnInsert(); return 0; }   // Alt+C -> Insert in column (prompt)
        break;
    case WM_SYSCHAR:
        if (wp == 'c' || wp == 'C') return 0;            // swallow Alt+C char (no menu beep)
        break;
    case WM_KEYDOWN:
        if ((GetKeyState(VK_CONTROL) & 0x8000) && wp == VK_SPACE) {
            showAutoComplete(hEd);                   // Ctrl+Space -> auto-complete
            return 0;
        }
        break;
    case WM_CHAR:
        if ((GetKeyState(VK_CONTROL) & 0x8000) && (wp == ' ' || wp == 0))
            return 0;                                // swallow Ctrl+Space char
        break;
    }
    LRESULT res = CallWindowProcA(g_editOldProc, hEd, msg, wp, lp);
    if (g_prefs.showWhitespace) {
        // Scrolling/editing must repaint the whole client so stale markers clear;
        // then overlay markers once the control has painted its text.
        switch (msg) {
        case WM_VSCROLL: case WM_HSCROLL: case WM_MOUSEWHEEL: case WM_KEYDOWN:
        case WM_CHAR: case WM_SIZE: case WM_PASTE: case WM_CUT:
            InvalidateRect(hEd, nullptr, FALSE);
            break;
        case WM_PAINT:
            drawWhitespace(hEd);
            break;
        }
    }
    switch (msg) {                 // keep the line-number gutter in sync
    case WM_VSCROLL: case WM_MOUSEWHEEL: case WM_KEYDOWN: case WM_KEYUP:
    case WM_CHAR: case WM_SIZE: case WM_LBUTTONDOWN: case WM_LBUTTONUP:
    case WM_PASTE: case WM_CUT:
        if (g_hGutter && hEd == g_hEdit) {
            RECT gr; GetWindowRect(g_hGutter, &gr);
            if (gr.right - gr.left != gutterWidth()) layout(g_hMain);   // digit count changed
            else InvalidateRect(g_hGutter, nullptr, FALSE);
        }
        // On big files we only colour the visible window, so re-run highlighting
        // when scrolling brings a new region into view -- but only ONCE the scroll
        // has SETTLED, never mid-drag. SB_THUMBTRACK fires continuously while the
        // thumb is moving; if we repainted then, it would fight the drag. We wait
        // for the thumb to be released / scrolling to end. The wheel has no end
        // event, so it debounces on the 120 ms timer. While the user is dragging,
        // the editor keeps the colours it already has (RichEdit retains formatting)
        // and nothing repaints over the scroll, so the thumb moves freely.
        bool scrollSettled =
            (msg == WM_MOUSEWHEEL) ||
            (msg == WM_VSCROLL &&
             (LOWORD(wp) == SB_ENDSCROLL || LOWORD(wp) == SB_THUMBPOSITION));
        if (hEd == g_hEdit && g_prefs.highlight && scrollSettled &&
            GetWindowTextLengthA(hEd) > 50000)
            { g_hlFull = true; SetTimer(g_hMain, 1, 120, nullptr); }
        break;
    }
    return res;
}

static INT_PTR CALLBACK AboutProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG: {
        HICON hi = LoadIconA(GetModuleHandleA(nullptr), MAKEINTRESOURCEA(IDI_APPICON));
        SendDlgItemMessageA(dlg, IDC_ABOUTICON, STM_SETICON, (WPARAM)hi, 0);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL) {
            EndDialog(dlg, IDOK); return TRUE;
        }
        break;
    }
    return FALSE;
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

// Show a computed result in the active grid + keep it for export.
static void showComputedResult(const QueryResult &rIn)
{
    g_lastResult = rIn;
    // Compare/Hierarchy build their result without marking it as a SELECT-style grid,
    // so showResult() would drop it silently. Flag any computed table here (the shared
    // entry point for every data tool) so it actually renders.
    if (!g_lastResult.columns.empty())
        g_lastResult.isSelect = true;
    if (g_activeTab >= 0 && g_activeTab < (int)g_tabs.size())
        g_tabs[g_activeTab]->lastResult = g_lastResult;
    // Make sure the output is on screen: if the editor is maximized the results grid
    // is hidden, so restore the split before showing the result.
    if (g_paneMode == 1) {
        g_paneMode = 0;
        if (g_hMain) layout(g_hMain);
    }
    showResult(g_lastResult);
}

// Keep a computed result (pivot / vlookup / data tools) as a named in-memory
// sheet, replacing any previous sheet of the same name, so the user can re-open
// it, chart it, run Data Tools on it, or rename/save it from Manage Local Sheets.
static void captureTempSheet(const std::string &name, const QueryResult &r)
{
    if (r.columns.empty()) return;
    bool replaced = false;
    for (auto &d : g_datasets) if (d.name == name) { d.data = r; replaced = true; break; }
    if (!replaced) {
        if (g_datasets.size() >= 25) {
            setStatus("Sheet limit (25) reached - result not kept as a sheet.");
            return;
        }
        g_datasets.push_back({ name, r });
    }
    setStatus(("Kept as sheet '" + name + "' - editable via Data Tools / Manage Local Sheets.").c_str());
}

// Capture the current result under a name (overwrites if name exists).
static void saveDataset(const std::string &name)
{
    if (g_lastResult.columns.empty()) { setStatus("No result to capture."); return; }
    bool replaced = false;
    for (auto &d : g_datasets)
        if (d.name == name) { d.data = g_lastResult; replaced = true; break; }
    if (!replaced) g_datasets.push_back({ name, g_lastResult });
    persistAllSheets();                              // keep the on-disk copy in sync
    setStatus(("Saved sheet " + name + " (" +
               std::to_string(g_lastResult.rows.size()) + " rows)").c_str());
}

// ---- generic text-input dialog ----
static std::string g_inputPrompt, g_inputValue;

static INT_PTR CALLBACK InputProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG:
        SetDlgItemTextA(dlg, IDC_INPUT_PROMPT, g_inputPrompt.c_str());
        SetDlgItemTextA(dlg, IDC_INPUT_EDIT,   g_inputValue.c_str());
        SetFocus(GetDlgItem(dlg, IDC_INPUT_EDIT));
        return FALSE;
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            char b[128] = {0};
            GetDlgItemTextA(dlg, IDC_INPUT_EDIT, b, sizeof(b));
            g_inputValue = b;
            EndDialog(dlg, IDOK); return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

static bool promptText(HWND owner, const std::string &prompt,
                       const std::string &initial, std::string &out)
{
    g_inputPrompt = prompt; g_inputValue = initial;
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(owner, GWLP_HINSTANCE);
    if (DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_INPUT), owner, InputProc) != IDOK)
        return false;
    out = g_inputValue;
    return true;
}

// One dialog for the import naming: schema (shown first) + table name / prefix.
static std::string g_impSchemaVal, g_impTableVal;
static INT_PTR CALLBACK ImpNameProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG:
        SetDlgItemTextA(dlg, IDC_IN_SCHEMA, g_impSchemaVal.c_str());
        SetDlgItemTextA(dlg, IDC_IN_TABLE,  g_impTableVal.c_str());
        SetFocus(GetDlgItem(dlg, IDC_IN_SCHEMA));
        return FALSE;
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            char b[256] = {0};
            GetDlgItemTextA(dlg, IDC_IN_SCHEMA, b, sizeof(b)); g_impSchemaVal = b;
            GetDlgItemTextA(dlg, IDC_IN_TABLE,  b, sizeof(b)); g_impTableVal  = b;
            EndDialog(dlg, IDOK); return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}
static bool promptImportName(HWND owner, std::string &schema, std::string &table)
{
    g_impSchemaVal = schema; g_impTableVal = table;
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(owner, GWLP_HINSTANCE);
    if (DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_IMPNAME), owner, ImpNameProc) != IDOK)
        return false;
    schema = g_impSchemaVal; table = g_impTableVal;
    return true;
}

// Jump the editor caret to a line number the user types (Ctrl+G).
static void doGotoLine()
{
    if (!g_hEdit) return;
    int total = (int)SendMessageA(g_hEdit, EM_GETLINECOUNT, 0, 0);
    std::string in;
    if (!promptText(g_hMain, "Go to line (1-" + std::to_string(total) + "):", "", in)) return;
    int ln = atoi(in.c_str());
    if (ln < 1) ln = 1;
    if (ln > total) ln = total;
    int idx = (int)SendMessageA(g_hEdit, EM_LINEINDEX, ln - 1, 0);
    if (idx < 0) idx = 0;
    int len = (int)SendMessageA(g_hEdit, EM_LINELENGTH, idx, 0);
    SendMessageA(g_hEdit, EM_SETSEL, idx, idx + len);   // select the whole line
    SendMessageA(g_hEdit, EM_SCROLLCARET, 0, 0);
    SetFocus(g_hEdit);
    if (g_hGutter) InvalidateRect(g_hGutter, nullptr, FALSE);
}

// ---- Find (Ctrl+F) / Find Next (F3): works in the editor or the result grid,
//      whichever currently has focus. Case-insensitive, wraps around.
static std::string g_findText;
static bool findInEditor(const std::string &q)
{
    DWORD a = 0, b = 0;
    SendMessageA(g_hEdit, EM_GETSEL, (WPARAM)&a, (LPARAM)&b);
    FINDTEXTEXA ft; ZeroMemory(&ft, sizeof(ft));
    ft.lpstrText = (LPSTR)q.c_str();
    ft.chrg.cpMin = (LONG)b; ft.chrg.cpMax = -1;
    LONG pos = (LONG)SendMessageA(g_hEdit, EM_FINDTEXTEX, FR_DOWN, (LPARAM)&ft);
    if (pos < 0) { ft.chrg.cpMin = 0; pos = (LONG)SendMessageA(g_hEdit, EM_FINDTEXTEX, FR_DOWN, (LPARAM)&ft); }
    if (pos < 0) return false;
    SendMessageA(g_hEdit, EM_SETSEL, ft.chrgText.cpMin, ft.chrgText.cpMax);
    SendMessageA(g_hEdit, EM_SCROLLCARET, 0, 0);
    SetFocus(g_hEdit);
    return true;
}
static bool findInGrid(const std::string &q)
{
    if (g_lastResult.rows.empty()) return false;
    std::string ql = upperStr(q);
    int n = (int)g_lastResult.rows.size();
    int cur = ListView_GetNextItem(g_hList, -1, LVNI_SELECTED);   // -1 if none
    for (int k = 1; k <= n; ++k) {
        int r = (cur + k) % n;                                    // wrap from current
        if (r < 0) r += n;
        for (const auto &cell : g_lastResult.rows[r]) {
            if (upperStr(cell).find(ql) != std::string::npos) {
                ListView_SetItemState(g_hList, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
                ListView_SetItemState(g_hList, r, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
                ListView_EnsureVisible(g_hList, r, FALSE);
                SetFocus(g_hList);
                setStatus(("Found in row " + std::to_string(r + 1)).c_str());
                return true;
            }
        }
    }
    return false;
}
static void runFind(const std::string &q)
{
    bool inEditor = (GetFocus() == g_hEdit);
    bool ok = inEditor ? findInEditor(q) : findInGrid(q);
    if (!ok) setStatus(("Not found: " + q).c_str());
}
static void doFind()
{
    std::string q;
    bool inEditor = (GetFocus() == g_hEdit);
    if (!promptText(g_hMain, inEditor ? "Find in editor:" : "Find in results:", g_findText, q) || q.empty())
        return;
    g_findText = q;
    runFind(q);
}
static void doFindNext()
{
    if (g_findText.empty()) { doFind(); return; }
    runFind(g_findText);
}

// ---- Find & Replace (editor) ----------------------------------------------
static std::string g_replaceText;

// Find q from the current selection end; selects the match. Keeps dialog focus
// (no SetFocus), so it works from the modal Replace dialog. Wraps to the top.
static bool editorFindNext(const std::string &q, bool matchCase)
{
    if (q.empty() || !g_hEdit) return false;
    DWORD a = 0, b = 0;
    SendMessageA(g_hEdit, EM_GETSEL, (WPARAM)&a, (LPARAM)&b);
    FINDTEXTEXA ft; ZeroMemory(&ft, sizeof(ft));
    ft.lpstrText = (LPSTR)q.c_str();
    ft.chrg.cpMin = (LONG)b; ft.chrg.cpMax = -1;
    DWORD flags = FR_DOWN | (matchCase ? FR_MATCHCASE : 0);
    LONG pos = (LONG)SendMessageA(g_hEdit, EM_FINDTEXTEX, flags, (LPARAM)&ft);
    if (pos < 0) { ft.chrg.cpMin = 0; pos = (LONG)SendMessageA(g_hEdit, EM_FINDTEXTEX, flags, (LPARAM)&ft); }
    if (pos < 0) return false;
    SendMessageA(g_hEdit, EM_SETSEL, ft.chrgText.cpMin, ft.chrgText.cpMax);
    SendMessageA(g_hEdit, EM_SCROLLCARET, 0, 0);
    return true;
}

// Replace every occurrence in the editor; returns how many were replaced.
static int replaceAllInEditor(const std::string &find, const std::string &repl, bool matchCase)
{
    if (find.empty() || !g_hEdit) return 0;
    std::string text = editorText();
    std::string out; out.reserve(text.size());
    int count = 0;
    auto eq = [&](char x, char y) {
        return matchCase ? (x == y) : (toupper((unsigned char)x) == toupper((unsigned char)y));
    };
    size_t i = 0, n = text.size(), m = find.size();
    while (i < n) {
        bool match = (i + m <= n);
        for (size_t k = 0; match && k < m; ++k) if (!eq(text[i + k], find[k])) match = false;
        if (match) { out += repl; i += m; ++count; }
        else       { out += text[i]; ++i; }
    }
    if (count > 0) {
        g_suppressChange = true;
        SetWindowTextA(g_hEdit, out.c_str());
        g_suppressChange = false;
        if (g_prefs.highlight) applySyntax(g_hEdit);
        markDirty();
    }
    return count;
}

static INT_PTR CALLBACK ReplaceProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    if (msg == WM_INITDIALOG) {
        SetDlgItemTextA(dlg, IDC_RPL_FIND, g_findText.c_str());
        SetDlgItemTextA(dlg, IDC_RPL_REPL, g_replaceText.c_str());
        return TRUE;
    }
    if (msg == WM_COMMAND) {
        auto getText = [&](int id) { char b[1024] = {0}; GetDlgItemTextA(dlg, id, b, sizeof(b)); return std::string(b); };
        bool mc = (IsDlgButtonChecked(dlg, IDC_RPL_CASE) == BST_CHECKED);
        switch (LOWORD(wp)) {
        case IDC_RPL_NEXT:
            g_findText = getText(IDC_RPL_FIND);
            if (!editorFindNext(g_findText, mc)) setStatus(("Not found: " + g_findText).c_str());
            return TRUE;
        case IDC_RPL_REPLACE: {
            g_findText = getText(IDC_RPL_FIND);
            g_replaceText = getText(IDC_RPL_REPL);
            if (g_findText.empty()) return TRUE;
            DWORD a = 0, b = 0; SendMessageA(g_hEdit, EM_GETSEL, (WPARAM)&a, (LPARAM)&b);
            std::string sel;
            if (b > a) {
                std::vector<char> tmp(b - a + 1, 0);
                TEXTRANGEA tr; tr.chrg.cpMin = (LONG)a; tr.chrg.cpMax = (LONG)b; tr.lpstrText = tmp.data();
                SendMessageA(g_hEdit, EM_GETTEXTRANGE, 0, (LPARAM)&tr);
                sel = tmp.data();
            }
            bool selMatches = mc ? (sel == g_findText) : (upperStr(sel) == upperStr(g_findText));
            if (selMatches) {
                SendMessageA(g_hEdit, EM_REPLACESEL, TRUE, (LPARAM)g_replaceText.c_str());
                markDirty();
                if (g_prefs.highlight) applySyntax(g_hEdit);
            }
            if (!editorFindNext(g_findText, mc)) setStatus("No more matches.");
            return TRUE;
        }
        case IDC_RPL_ALL: {
            g_findText = getText(IDC_RPL_FIND);
            g_replaceText = getText(IDC_RPL_REPL);
            int c = replaceAllInEditor(g_findText, g_replaceText, mc);
            setStatus(("Replaced " + std::to_string(c) + " occurrence(s).").c_str());
            return TRUE;
        }
        case IDCANCEL:
            EndDialog(dlg, 0);
            return TRUE;
        }
    }
    return FALSE;
}

static void doReplace()
{
    if (!g_hEdit) return;
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(g_hMain, GWLP_HINSTANCE);
    DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_REPLACE), g_hMain, ReplaceProc);
}

// ---- Object templates ----------------------------------------------------
static std::string templatesDir()
{
    if (g_prefs.workspace.empty()) return "";
    return g_prefs.workspace + "\\templates";
}
static void replaceAll(std::string &s, const std::string &from, const std::string &to)
{
    if (from.empty()) return;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) { s.replace(pos, from.size(), to); pos += to.size(); }
}

// Built-in, formatted skeletons. <name> is filled from the user's input; other
// <...> placeholders (e.g. <table_name>) are left for the user to complete.
static std::string builtinTemplate(const std::string &kind)
{
    if (kind == "PROCEDURE") return
        "CREATE OR REPLACE PROCEDURE <name> (\n"
        "    -- p_param IN  VARCHAR2,\n"
        "    -- p_out   OUT NUMBER\n"
        ")\nAS\nBEGIN\n    NULL;\n"
        "EXCEPTION\n    WHEN OTHERS THEN\n        RAISE;\n"
        "END <name>;\n/\n";
    if (kind == "FUNCTION") return
        "CREATE OR REPLACE FUNCTION <name> (\n"
        "    -- p_param IN VARCHAR2\n"
        ")\nRETURN VARCHAR2\nAS\n    v_result VARCHAR2(4000);\n"
        "BEGIN\n    RETURN v_result;\n"
        "EXCEPTION\n    WHEN OTHERS THEN\n        RAISE;\n"
        "END <name>;\n/\n";
    if (kind == "PACKAGE") return
        "CREATE OR REPLACE PACKAGE <name> AS\n"
        "    -- PROCEDURE do_something;\n"
        "    -- FUNCTION  get_value RETURN NUMBER;\n"
        "END <name>;\n/\n\n"
        "CREATE OR REPLACE PACKAGE BODY <name> AS\n"
        "    -- PROCEDURE do_something IS\n"
        "    -- BEGIN\n    --     NULL;\n    -- END do_something;\n"
        "END <name>;\n/\n";
    if (kind == "TABLE") return
        "CREATE TABLE <name> (\n"
        "    id          NUMBER          GENERATED BY DEFAULT AS IDENTITY,\n"
        "    name        VARCHAR2(100)   NOT NULL,\n"
        "    created_on  DATE            DEFAULT SYSDATE,\n"
        "    CONSTRAINT <name>_pk PRIMARY KEY (id)\n"
        ");\n";
    if (kind == "VIEW") return
        "CREATE OR REPLACE VIEW <name> AS\n"
        "SELECT *\nFROM   <source_table>\nWHERE  1 = 1;\n";
    if (kind == "SEQUENCE") return
        "CREATE SEQUENCE <name>\n"
        "    START WITH 1\n    INCREMENT BY 1\n    NOCACHE\n    NOCYCLE;\n";
    if (kind == "TRIGGER") return
        "CREATE OR REPLACE TRIGGER <name>\n"
        "BEFORE INSERT OR UPDATE ON <table_name>\n"
        "FOR EACH ROW\nBEGIN\n    NULL;\nEND <name>;\n/\n";
    if (kind == "SYNONYM") return
        "CREATE OR REPLACE SYNONYM <name> FOR <target_object>;\n";
    return "";
}

// Canonical override-file name for a built-in kind, e.g. "PROCEDURE" -> "Procedure.sql".
static std::string builtinFileName(const std::string &kind)
{
    std::string out;
    for (size_t i = 0; i < kind.size(); ++i)
        out += (i == 0) ? (char)toupper((unsigned char)kind[i])
                        : (char)tolower((unsigned char)kind[i]);
    return out + ".sql";
}
static std::string readFileText(const std::string &path)
{
    std::string body; FILE *f = fopen(path.c_str(), "rb");
    if (f) { char buf[4096]; size_t n; while ((n = fread(buf, 1, sizeof(buf), f)) > 0) body.append(buf, n); fclose(f); }
    return body;
}
static bool writeFileText(const std::string &path, const std::string &text)
{
    FILE *f = fopen(path.c_str(), "wb"); if (!f) return false;
    fwrite(text.data(), 1, text.size(), f); fclose(f); return true;
}
// Built-in template text, preferring the user's edited override file if present.
static std::string templateTextForKind(const std::string &kind)
{
    std::string dir = templatesDir();
    if (!dir.empty()) {
        std::string body = readFileText(dir + "\\" + builtinFileName(kind));
        if (!body.empty()) return body;
    }
    return builtinTemplate(kind);
}

// Open a template in a fresh tab (reusing the current tab only if it's blank),
// substituting <name>/<NAME> when a name is given.
static void applyTemplate(std::string tpl, const std::string &name)
{
    if (tpl.empty()) { setStatus("Empty template."); return; }
    if (!name.empty()) {
        replaceAll(tpl, "<name>", name);
        std::string up; for (char c : name) up += (char)toupper((unsigned char)c);
        replaceAll(tpl, "<NAME>", up);
    }
    std::string cur = editorText();
    bool blank = cur.find_first_not_of(" \t\r\n") == std::string::npos;
    if (!blank) addTab();
    SetWindowTextA(g_hEdit, toCrlf(tpl).c_str());
    if (g_prefs.highlight) applySyntax(g_hEdit);
    setStatus("Template loaded - review and run it.");
}

// Built-in template chosen from the Templates menu -> ask for a name, then open.
static void newFromBuiltin(HWND owner, const char *kind)
{
    std::string name;
    if (!promptText(owner, std::string("New ") + kind +
                    " name (blank keeps the <name> placeholder):", "", name)) return;
    applyTemplate(templateTextForKind(kind), name);
}

// Save the current editor as a reusable template under <workspace>\templates.
static void doSaveTemplate(HWND owner)
{
    std::string dir = templatesDir();
    if (dir.empty()) { setStatus("Set a workspace folder in Preferences to save templates."); return; }
    std::string body = editorText();
    if (body.find_first_not_of(" \t\r\n") == std::string::npos) { setStatus("Editor is empty - nothing to save."); return; }
    std::string name;
    if (!promptText(owner, "Save current editor as template named:", "", name) || name.empty()) return;
    std::string safe = sanitizeFileName(name);
    if (safe.empty()) { setStatus("Invalid template name."); return; }
    CreateDirectoryA(g_prefs.workspace.c_str(), nullptr);
    CreateDirectoryA(dir.c_str(), nullptr);
    std::string path = dir + "\\" + safe + ".sql";
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) { setStatus("Could not write template file."); return; }
    fwrite(body.data(), 1, body.size(), f);
    fclose(f);
    setStatus(("Saved template '" + safe + "'.").c_str());
}

static std::vector<std::string> g_tplFiles;   // full paths, parallel to the picker list
static int         g_tplPickSel = -1;
static std::string g_tplPickName;

static INT_PTR CALLBACK TplPickProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG: {
        HWND lb = GetDlgItem(dlg, IDC_TPLPICK_LIST);
        for (auto &p : g_tplFiles) {
            std::string base = p;
            size_t s = base.find_last_of("\\/"); if (s != std::string::npos) base = base.substr(s + 1);
            size_t d = base.rfind(".sql");        if (d != std::string::npos) base = base.substr(0, d);
            SendMessageA(lb, LB_ADDSTRING, 0, (LPARAM)base.c_str());
        }
        if (!g_tplFiles.empty()) SendMessageA(lb, LB_SETCURSEL, 0, 0);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            g_tplPickSel = (int)SendDlgItemMessageA(dlg, IDC_TPLPICK_LIST, LB_GETCURSEL, 0, 0);
            char nm[128] = ""; GetDlgItemTextA(dlg, IDC_TPLPICK_NAME, nm, sizeof(nm));
            g_tplPickName = nm;
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

// Pick a saved template, supply a name, open it in a new tab.
static void doNewFromTemplate(HWND owner)
{
    std::string dir = templatesDir();
    if (dir.empty()) { setStatus("Set a workspace folder in Preferences to use saved templates."); return; }
    g_tplFiles.clear();
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((dir + "\\*.sql").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do { g_tplFiles.push_back(dir + "\\" + fd.cFileName); } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    if (g_tplFiles.empty()) { setStatus("No saved templates yet - use 'Save Editor as Template' first."); return; }
    g_tplPickSel = -1; g_tplPickName.clear();
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(owner, GWLP_HINSTANCE);
    if (DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_TPLPICK), owner, TplPickProc) != IDOK) return;
    if (g_tplPickSel < 0 || g_tplPickSel >= (int)g_tplFiles.size()) { setStatus("No template selected."); return; }
    FILE *f = fopen(g_tplFiles[g_tplPickSel].c_str(), "rb");
    if (!f) { setStatus("Could not read template."); return; }
    std::string body; char buf[4096]; size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) body.append(buf, n);
    fclose(f);
    applyTemplate(body, g_tplPickName);
}

// ---- Manage Templates: edit / update / restore ---------------------------
struct TplItem { std::string name, file, kind; bool builtin; };
static std::vector<TplItem> g_tplMan;
static int g_tplManAction = 0;   // 1 = open-in-editor requested after dialog closes
static int g_tplManSel    = -1;

static const char *kTplKinds[] = {
    "PROCEDURE","FUNCTION","PACKAGE","TABLE","VIEW","SEQUENCE","TRIGGER","SYNONYM"
};

static void buildTplManList()
{
    g_tplMan.clear();
    std::string dir = templatesDir();
    for (auto *k : kTplKinds) {
        TplItem it; it.kind = k; it.builtin = true;
        std::string base = builtinFileName(k);              // e.g. Procedure.sql
        it.name = base.substr(0, base.size() - 4) + "   [built-in]";
        it.file = dir.empty() ? "" : dir + "\\" + base;
        g_tplMan.push_back(it);
    }
    if (!dir.empty()) {
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA((dir + "\\*.sql").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                std::string fn = fd.cFileName;
                bool isBuiltin = false;
                for (auto *k : kTplKinds)
                    if (_stricmp(fn.c_str(), builtinFileName(k).c_str()) == 0) { isBuiltin = true; break; }
                if (isBuiltin) continue;                     // already listed above
                TplItem it; it.builtin = false; it.file = dir + "\\" + fn;
                size_t d = fn.rfind(".sql"); it.name = (d != std::string::npos) ? fn.substr(0, d) : fn;
                g_tplMan.push_back(it);
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
    }
}

static void tplManRepopulate(HWND dlg)
{
    SendDlgItemMessageA(dlg, IDC_TPLMAN_LIST, LB_RESETCONTENT, 0, 0);
    for (auto &i : g_tplMan)
        SendDlgItemMessageA(dlg, IDC_TPLMAN_LIST, LB_ADDSTRING, 0, (LPARAM)i.name.c_str());
    if (!g_tplMan.empty()) SendDlgItemMessageA(dlg, IDC_TPLMAN_LIST, LB_SETCURSEL, 0, 0);
}

static bool tplEnsureDir(HWND dlg)
{
    if (templatesDir().empty()) {
        MessageBoxA(dlg, "Set a workspace folder in Preferences first - templates are stored there.",
                    "Manage Templates", MB_ICONINFORMATION);
        return false;
    }
    CreateDirectoryA(g_prefs.workspace.c_str(), nullptr);
    CreateDirectoryA(templatesDir().c_str(), nullptr);
    return true;
}

static INT_PTR CALLBACK TplManProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG:
        tplManRepopulate(dlg);
        return TRUE;
    case WM_COMMAND: {
        int cmd = LOWORD(wp);
        int s = (int)SendDlgItemMessageA(dlg, IDC_TPLMAN_LIST, LB_GETCURSEL, 0, 0);
        bool have = (s >= 0 && s < (int)g_tplMan.size());
        if (cmd == IDC_TPLMAN_OPEN) {
            if (!have) return TRUE;
            g_tplManSel = s; g_tplManAction = 1;       // open after the dialog closes
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (cmd == IDC_TPLMAN_UPDATE) {
            if (!have || !tplEnsureDir(dlg)) return TRUE;
            TplItem &it = g_tplMan[s];
            std::string body = editorText();
            if (body.find_first_not_of(" \t\r\n") == std::string::npos) {
                MessageBoxA(dlg, "The editor is empty - nothing to save.", "Manage Templates", MB_ICONINFORMATION);
                return TRUE;
            }
            std::string path = it.file.empty()
                ? (templatesDir() + "\\" + builtinFileName(it.kind)) : it.file;
            if (writeFileText(path, body))
                MessageBoxA(dlg, "Template updated from the current editor.", "Manage Templates", MB_ICONINFORMATION);
            else
                MessageBoxA(dlg, "Could not write the template file.", "Manage Templates", MB_ICONERROR);
            return TRUE;
        }
        if (cmd == IDC_TPLMAN_RESTORE) {
            if (!have) return TRUE;
            TplItem &it = g_tplMan[s];
            if (!it.builtin) {
                MessageBoxA(dlg, "Restore applies to built-in templates only.", "Manage Templates", MB_ICONINFORMATION);
                return TRUE;
            }
            if (!tplEnsureDir(dlg)) return TRUE;
            std::string path = templatesDir() + "\\" + builtinFileName(it.kind);
            if (writeFileText(path, builtinTemplate(it.kind)))
                MessageBoxA(dlg, "The original built-in template has been restored.", "Manage Templates", MB_ICONINFORMATION);
            return TRUE;
        }
        if (cmd == IDC_TPLMAN_DELETE) {
            if (!have) return TRUE;
            TplItem &it = g_tplMan[s];
            if (it.builtin) {
                MessageBoxA(dlg, "Built-in templates can't be deleted - use Restore Original instead.",
                            "Manage Templates", MB_ICONINFORMATION);
                return TRUE;
            }
            if (MessageBoxA(dlg, ("Delete template '" + it.name + "'?").c_str(),
                            "Manage Templates", MB_YESNO | MB_ICONQUESTION) != IDYES) return TRUE;
            DeleteFileA(it.file.c_str());
            buildTplManList();
            tplManRepopulate(dlg);
            return TRUE;
        }
        if (cmd == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    }
    return FALSE;
}

static void doManageTemplates(HWND owner)
{
    buildTplManList();
    g_tplManAction = 0; g_tplManSel = -1;
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(owner, GWLP_HINSTANCE);
    DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_TPLMAN), owner, TplManProc);
    if (g_tplManAction == 1 && g_tplManSel >= 0 && g_tplManSel < (int)g_tplMan.size()) {
        TplItem &it = g_tplMan[g_tplManSel];
        std::string text = it.builtin ? templateTextForKind(it.kind) : readFileText(it.file);
        applyTemplate(text, "");      // open the raw template (placeholders intact) for editing
        setStatus("Editing template - change it, then Templates > Manage Templates > Update from Editor.");
    }
}

// Save the current result as a named local sheet (max 25).
static void saveResultAsSheet(HWND hwnd)
{
    if (g_lastResult.columns.empty()) {
        MessageBoxA(hwnd, "Run a query first - there's no result to save.",
                    "Local Sheets", MB_ICONINFORMATION);
        return;
    }
    if (g_datasets.size() >= 25) {
        MessageBoxA(hwnd, "You already have 25 local sheets. Please remove some "
                          "(Data > Manage Local Sheets) before adding more.",
                    "Local Sheets full", MB_ICONWARNING);
        return;
    }
    std::string name;
    std::string suggested = "Sheet" + std::to_string(g_datasets.size() + 1);
    if (!promptText(hwnd, "Name this local sheet:", suggested, name)) return;
    if (name.empty()) { setStatus("Sheet name cannot be empty."); return; }
    saveDataset(name);
}

static INT_PTR CALLBACK SheetsProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG:
        for (auto &d : g_datasets)
            SendDlgItemMessageA(dlg, IDC_SHEETS_LIST, LB_ADDSTRING, 0,
                                (LPARAM)(d.name + "  (" +
                                std::to_string(d.data.rows.size()) + " rows)").c_str());
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_SHEETS_LIST && HIWORD(wp) == LBN_DBLCLK) {
            SendMessageA(dlg, WM_COMMAND, MAKEWPARAM(IDC_SHEETS_VIEW, BN_CLICKED), 0);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_SHEETS_VIEW) {
            int sel = (int)SendDlgItemMessageA(dlg, IDC_SHEETS_LIST, LB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < (int)g_datasets.size()) {
                showComputedResult(g_datasets[sel].data);
                g_lastResultSql.clear();             // a sheet, not a live SELECT
                setStatus(("Viewing sheet '" + g_datasets[sel].name + "'.").c_str());
                EndDialog(dlg, IDOK);
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_SHEETS_RENAME) {
            int sel = (int)SendDlgItemMessageA(dlg, IDC_SHEETS_LIST, LB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < (int)g_datasets.size()) {
                std::string nn;
                if (promptText(dlg, "Rename / save sheet as:", g_datasets[sel].name, nn) && !nn.empty()) {
                    g_datasets[sel].name = nn;
                    std::string disp = nn + "  (" +
                        std::to_string(g_datasets[sel].data.rows.size()) + " rows)";
                    SendDlgItemMessageA(dlg, IDC_SHEETS_LIST, LB_DELETESTRING, sel, 0);
                    SendDlgItemMessageA(dlg, IDC_SHEETS_LIST, LB_INSERTSTRING, sel, (LPARAM)disp.c_str());
                    SendDlgItemMessageA(dlg, IDC_SHEETS_LIST, LB_SETCURSEL, sel, 0);
                    persistAllSheets();
                }
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_SHEETS_DEL) {
            int sel = (int)SendDlgItemMessageA(dlg, IDC_SHEETS_LIST, LB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < (int)g_datasets.size()) {
                g_datasets.erase(g_datasets.begin() + sel);
                SendDlgItemMessageA(dlg, IDC_SHEETS_LIST, LB_DELETESTRING, sel, 0);
                persistAllSheets();                  // sync the on-disk copy
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL) {
            EndDialog(dlg, IDOK); return TRUE;
        }
        break;
    }
    return FALSE;
}

static void manageSheets(HWND hwnd)
{
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE);
    DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_SHEETS), hwnd, SheetsProc);
}

// One-line preview of a statement for the history list.
static std::string oneLine(const std::string &s)
{
    std::string o;
    for (char c : s) o += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
    if (o.size() > 200) o = o.substr(0, 200) + "...";
    return o;
}

static INT_PTR CALLBACK HistoryProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG:
        for (size_t i = g_history.size(); i-- > 0; )      // newest first
            SendDlgItemMessageA(dlg, IDC_HIST_LIST, LB_ADDSTRING, 0,
                                (LPARAM)oneLine(g_history[i]).c_str());
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_HIST_LIST && HIWORD(wp) == LBN_DBLCLK) {
            int sel = (int)SendDlgItemMessageA(dlg, IDC_HIST_LIST, LB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < (int)g_history.size()) {
                const std::string &stmt = g_history[g_history.size() - 1 - sel];
                g_suppressChange = true;
                SetWindowTextA(g_hEdit, stmt.c_str());
                g_suppressChange = false;
                if (g_activeTab >= 0) { g_tabs[g_activeTab]->dirty = true; updateTabLabel(g_activeTab); }
                if (g_prefs.highlight) applySyntax(g_hEdit);
            }
            EndDialog(dlg, IDOK); return TRUE;
        }
        if (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL) { EndDialog(dlg, IDOK); return TRUE; }
        break;
    }
    return FALSE;
}

static void showHistory(HWND hwnd)
{
    if (g_history.empty()) { setStatus("No history yet - run a statement first."); return; }
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE);
    DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_HISTORY), hwnd, HistoryProc);
}

// ============================================================================
//  Column statistics (grid right-click)
// ============================================================================
static void showColumnStats(HWND hwnd)
{
    int col = g_ctxCol;
    if (col < 0 || col >= (int)g_lastResult.columns.size()) { setStatus("Right-click a column first."); return; }
    int count = 0, nulls = 0; std::vector<double> nums; std::vector<std::string> vals; bool numeric = true;
    for (auto &row : g_lastResult.rows) {
        ++count; std::string v = col < (int)row.size() ? row[col] : std::string();
        if (v.empty() || v == "(null)") { ++nulls; continue; }
        vals.push_back(v);
        if (looksNumeric(v)) nums.push_back(atof(v.c_str())); else numeric = false;
    }
    std::vector<std::string> dv = vals; std::sort(dv.begin(), dv.end());
    dv.erase(std::unique(dv.begin(), dv.end()), dv.end());
    std::string s = "Column: " + g_lastResult.columns[col] + "\n\n";
    char b[256];
    snprintf(b, sizeof(b), "Rows: %d\nNon-null: %d\nNulls: %d\nDistinct: %d\n", count, count - nulls, nulls, (int)dv.size()); s += b;
    if (numeric && !nums.empty()) {
        double mn = nums[0], mx = nums[0], sum = 0; for (double d : nums) { if (d<mn) mn=d; if (d>mx) mx=d; sum+=d; }
        double avg = sum / nums.size(); double var = 0; for (double d : nums) var += (d-avg)*(d-avg);
        double sd = sqrt(var / nums.size());
        std::vector<double> sn = nums; std::sort(sn.begin(), sn.end()); size_t m = sn.size()/2;
        double med = (sn.size()%2) ? sn[m] : (sn[m-1]+sn[m])/2;
        snprintf(b, sizeof(b), "\nMin: %g\nMax: %g\nSum: %g\nAverage: %g\nStd dev: %g\nMedian: %g\n", mn, mx, sum, avg, sd, med); s += b;
    } else if (!numeric) {
        s += "\n(non-numeric column - numeric stats omitted)\n";
    }
    MessageBoxA(hwnd, s.c_str(), "Column statistics", MB_OK | MB_ICONINFORMATION);
}

// ============================================================================
//  Multi-column sort (Data > Multi-column Sort)
// ============================================================================
static std::vector<std::pair<int,bool>> g_multiSortKeys;   // (column, ascending)

static void applyMultiSort(const std::vector<std::pair<int,bool>> &keys)
{
    if (g_lastResult.rows.empty() || keys.empty()) return;
    std::vector<int> idx(g_lastResult.rows.size());
    for (size_t i = 0; i < idx.size(); ++i) idx[i] = (int)i;
    std::stable_sort(idx.begin(), idx.end(), [&](int a, int b) {
        for (auto &k : keys) {
            int col = k.first; bool asc = k.second;
            const std::string &va = col < (int)g_lastResult.rows[a].size() ? g_lastResult.rows[a][col] : std::string();
            const std::string &vb = col < (int)g_lastResult.rows[b].size() ? g_lastResult.rows[b][col] : std::string();
            int c;
            if (looksNumeric(va) && looksNumeric(vb)) { double da=atof(va.c_str()), db=atof(vb.c_str()); c = da<db?-1:da>db?1:0; }
            else c = va.compare(vb);
            if (c) return asc ? (c < 0) : (c > 0);
        }
        return false;
    });
    QueryResult sorted = g_lastResult;
    for (size_t i = 0; i < idx.size(); ++i) sorted.rows[i] = g_lastResult.rows[idx[i]];
    g_lastResult = sorted;
    showResult(g_lastResult);
}
static INT_PTR CALLBACK SortNProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    HWND lb = GetDlgItem(dlg, IDC_SORT_LIST);
    switch (msg) {
    case WM_INITDIALOG:
        for (auto &c : g_lastResult.columns)
            SendDlgItemMessageA(dlg, IDC_SORT_COL, CB_ADDSTRING, 0, (LPARAM)c.c_str());
        SendDlgItemMessageA(dlg, IDC_SORT_COL, CB_SETCURSEL, 0, 0);
        return TRUE;
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id == IDC_SORT_ADD) {
            int ci = (int)SendDlgItemMessageA(dlg, IDC_SORT_COL, CB_GETCURSEL, 0, 0);
            if (ci >= 0) {
                char c[256] = {0}; SendDlgItemMessageA(dlg, IDC_SORT_COL, CB_GETLBTEXT, ci, (LPARAM)c);
                std::string e = std::string(c) + "  (ASC)";
                int li = (int)SendMessageA(lb, LB_ADDSTRING, 0, (LPARAM)e.c_str());
                SendMessageA(lb, LB_SETITEMDATA, li, ci);
            }
            return TRUE;
        }
        if (id == IDC_SORT_REMOVE) { int s=(int)SendMessageA(lb,LB_GETCURSEL,0,0); if (s>=0) SendMessageA(lb,LB_DELETESTRING,s,0); return TRUE; }
        if (id == IDC_SORT_DIR) {
            int s=(int)SendMessageA(lb,LB_GETCURSEL,0,0);
            if (s>=0) { char t[300]={0}; SendMessageA(lb,LB_GETTEXT,s,(LPARAM)t); int data=(int)SendMessageA(lb,LB_GETITEMDATA,s,0);
                std::string str=t; bool asc = str.find("(ASC)")!=std::string::npos;
                std::string base = str.substr(0, str.rfind("  (")); std::string ne = base + (asc ? "  (DESC)" : "  (ASC)");
                SendMessageA(lb,LB_DELETESTRING,s,0); SendMessageA(lb,LB_INSERTSTRING,s,(LPARAM)ne.c_str());
                SendMessageA(lb,LB_SETITEMDATA,s,data); SendMessageA(lb,LB_SETCURSEL,s,0); }
            return TRUE;
        }
        if (id == IDC_SORT_UP || id == IDC_SORT_DOWN) {
            int s=(int)SendMessageA(lb,LB_GETCURSEL,0,0), n=(int)SendMessageA(lb,LB_GETCOUNT,0,0);
            int ns = s + (id==IDC_SORT_UP ? -1 : 1);
            if (s>=0 && ns>=0 && ns<n) { char t[300]={0}; SendMessageA(lb,LB_GETTEXT,s,(LPARAM)t); int data=(int)SendMessageA(lb,LB_GETITEMDATA,s,0);
                SendMessageA(lb,LB_DELETESTRING,s,0); SendMessageA(lb,LB_INSERTSTRING,ns,(LPARAM)t);
                SendMessageA(lb,LB_SETITEMDATA,ns,data); SendMessageA(lb,LB_SETCURSEL,ns,0); }
            return TRUE;
        }
        if (id == IDOK) {
            int n=(int)SendMessageA(lb,LB_GETCOUNT,0,0); g_multiSortKeys.clear();
            for (int i=0;i<n;++i) { char t[300]={0}; SendMessageA(lb,LB_GETTEXT,i,(LPARAM)t); int data=(int)SendMessageA(lb,LB_GETITEMDATA,i,0);
                g_multiSortKeys.push_back({ data, std::string(t).find("(ASC)")!=std::string::npos }); }
            EndDialog(dlg, 1); return TRUE;
        }
        if (id == IDCANCEL) { EndDialog(dlg, 0); return TRUE; }
        break;
    }
    }
    return FALSE;
}
static void showMultiSort(HWND hwnd)
{
    if (g_lastResult.columns.empty()) { setStatus("Run a query first."); return; }
    g_multiSortKeys.clear();
    if (DialogBoxA((HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE),
                   MAKEINTRESOURCEA(IDD_SORTN), hwnd, SortNProc) == 1)
        applyMultiSort(g_multiSortKeys);
}

// ============================================================================
//  SQL history into an editable tab
// ============================================================================
static void historyToTab(HWND hwnd)
{
    (void)hwnd;
    if (g_history.empty()) { setStatus("No history yet - run a statement first."); return; }
    std::string text = "-- SQL history (newest first). Edit, copy or delete freely.\n\n";
    for (size_t i = g_history.size(); i-- > 0; ) {
        std::string st = g_history[i];
        while (!st.empty() && (st.back()=='\n' || st.back()=='\r' || st.back()==' ')) st.pop_back();
        if (!st.empty() && st.back() != ';') st += ";";
        text += st; text += "\n\n";
    }
    addTab();
    Tab *t = g_tabs[g_activeTab];
    g_suppressChange = true;
    SetWindowTextA(t->edit, text.c_str());
    g_suppressChange = false;
    t->title = "History"; updateTabLabel(g_activeTab);
    if (g_prefs.highlight) applySyntax(t->edit);
    setStatus("SQL history opened in a new tab.");
}

// ============================================================================
//  Goal vs column (Data > Goal vs column)
// ============================================================================
static void applyGoal(int col, double goal)
{
    if (col < 0 || col >= (int)g_lastResult.columns.size()) return;
    QueryResult r = g_lastResult;
    char gb[32]; snprintf(gb, sizeof(gb), "%g", goal);
    r.columns.push_back("GOAL"); r.columns.push_back("STATUS"); r.columns.push_back("DIFF");
    for (auto &row : r.rows) {
        std::string v = col < (int)row.size() ? row[col] : std::string();
        std::string status, diff;
        if (v.empty() || v == "(null)" || !looksNumeric(v)) { status = "-"; diff = ""; }
        else { double d = atof(v.c_str()) - goal; status = d > 0 ? "Above" : d < 0 ? "Below" : "Equal";
               char db[32]; snprintf(db, sizeof(db), "%g", d); diff = db; }
        row.push_back(gb); row.push_back(status); row.push_back(diff);
    }
    g_lastResult = r; showResult(g_lastResult);
    setStatus("Goal columns added (GOAL / STATUS / DIFF).");
}
static INT_PTR CALLBACK GoalProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_INITDIALOG:
        for (auto &c : g_lastResult.columns)
            SendDlgItemMessageA(dlg, IDC_GOAL_COL, CB_ADDSTRING, 0, (LPARAM)c.c_str());
        SendDlgItemMessageA(dlg, IDC_GOAL_COL, CB_SETCURSEL, 0, 0);
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            int ci = (int)SendDlgItemMessageA(dlg, IDC_GOAL_COL, CB_GETCURSEL, 0, 0);
            char vbuf[64] = {0}; GetDlgItemTextA(dlg, IDC_GOAL_VAL, vbuf, sizeof(vbuf));
            if (ci < 0 || vbuf[0] == 0) { MessageBoxA(dlg, "Pick a column and enter a target value.", "Goal vs column", MB_OK | MB_ICONINFORMATION); return TRUE; }
            EndDialog(dlg, 1); applyGoal(ci, atof(vbuf)); return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, 0); return TRUE; }
        break;
    }
    return FALSE;
}
static void showGoal(HWND hwnd)
{
    if (g_lastResult.columns.empty()) { setStatus("Run a query first."); return; }
    DialogBoxA((HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE),
               MAKEINTRESOURCEA(IDD_GOAL), hwnd, GoalProc);
}

// ============================================================================
//  Visual Query Builder - Phase 1 (table + checkable columns -> live SELECT)
// ============================================================================
static std::string g_qbResultSql;
static std::vector<std::string> g_qbCols;   // columns of the table currently selected in the builder

static void qbBuildSql(HWND dlg)
{
    char tbl[160] = {0};
    int ti = (int)SendDlgItemMessageA(dlg, IDC_QB_TABLE, CB_GETCURSEL, 0, 0);
    if (ti >= 0) SendDlgItemMessageA(dlg, IDC_QB_TABLE, CB_GETLBTEXT, ti, (LPARAM)tbl);
    HWND lv = GetDlgItem(dlg, IDC_QB_COLS);
    int n = ListView_GetItemCount(lv);
    std::string cols; int checked = 0;
    for (int i = 0; i < n; ++i) {
        if (ListView_GetCheckState(lv, i)) {
            char c[160] = {0}; ListView_GetItemText(lv, i, 0, c, sizeof(c));
            if (checked++) cols += ", ";
            cols += c;
        }
    }
    bool distinct = IsDlgButtonChecked(dlg, IDC_QB_DISTINCT) == BST_CHECKED;
    char wh[1024] = {0}; GetDlgItemTextA(dlg, IDC_QB_WHERE, wh, sizeof(wh));
    std::string w = wh; size_t a = w.find_first_not_of(" \t");
    if (a == std::string::npos) w.clear(); else { w = w.substr(a); while (!w.empty() && (w.back()==' '||w.back()=='\t')) w.pop_back(); }

    std::string sql = "SELECT ";
    if (distinct) sql += "DISTINCT ";
    sql += (checked ? cols : std::string("*"));
    sql += "\r\nFROM " + std::string(tbl[0] ? tbl : "<table>");
    if (!w.empty()) sql += "\r\nWHERE " + w;
    sql += ";";
    SetDlgItemTextA(dlg, IDC_QB_SQL, sql.c_str());
}
static void qbLoadColumns(HWND dlg, const std::string &table)
{
    HWND lv = GetDlgItem(dlg, IDC_QB_COLS);
    ListView_DeleteAllItems(lv);
    g_qbCols.clear();
    if (!table.empty() && g_db.isConnected()) {
        std::string up = table; for (char &c : up) c = (char)toupper((unsigned char)c);
        QueryResult r = g_db.execute("SELECT column_name FROM user_tab_columns WHERE table_name='" + up + "' ORDER BY column_id");
        if (r.ok) {
            int i = 0;
            for (auto &row : r.rows) {
                if (row.empty()) continue;
                g_qbCols.push_back(row[0]);
                LVITEMA it = {0}; it.mask = LVIF_TEXT; it.iItem = i; it.pszText = (LPSTR)row[0].c_str();
                ListView_InsertItem(lv, &it);
                ListView_SetCheckState(lv, i, TRUE);
                ++i;
            }
        }
    }
    qbBuildSql(dlg);
}
static std::string g_qbCondResult;   // condition text built by the sub-dialog
static std::string g_qbCondConn;     // chosen connector (AND/OR)

static std::string qbQuote(const std::string &v)
{
    std::string t = v; size_t a = t.find_first_not_of(" \t");
    if (a == std::string::npos) return "''";
    size_t b = t.find_last_not_of(" \t"); t = t.substr(a, b - a + 1);
    if (looksNumeric(t)) return t;
    if (t.size() >= 2 && t.front() == '\'' && t.back() == '\'') return t;   // already quoted
    std::string out = "'"; for (char c : t) { if (c == '\'') out += "''"; else out += c; } out += "'";
    return out;
}
static INT_PTR CALLBACK QCondProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_INITDIALOG: {
        SendDlgItemMessageA(dlg, IDC_QC_CONN, CB_ADDSTRING, 0, (LPARAM)"AND");
        SendDlgItemMessageA(dlg, IDC_QC_CONN, CB_ADDSTRING, 0, (LPARAM)"OR");
        SendDlgItemMessageA(dlg, IDC_QC_CONN, CB_SETCURSEL, 0, 0);
        for (auto &c : g_qbCols) SendDlgItemMessageA(dlg, IDC_QC_COL, CB_ADDSTRING, 0, (LPARAM)c.c_str());
        if (!g_qbCols.empty()) SendDlgItemMessageA(dlg, IDC_QC_COL, CB_SETCURSEL, 0, 0);
        const char *ops[] = { "=", "<>", ">", "<", ">=", "<=", "LIKE", "NOT LIKE", "IN", "IS NULL", "IS NOT NULL", "BETWEEN" };
        for (auto o : ops) SendDlgItemMessageA(dlg, IDC_QC_OP, CB_ADDSTRING, 0, (LPARAM)o);
        SendDlgItemMessageA(dlg, IDC_QC_OP, CB_SETCURSEL, 0, 0);
        EnableWindow(GetDlgItem(dlg, IDC_QC_VAL2), FALSE);
        return TRUE;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp), code = HIWORD(wp);
        if (id == IDC_QC_OP && code == CBN_SELCHANGE) {
            char op[32] = {0}; int oi = (int)SendDlgItemMessageA(dlg, IDC_QC_OP, CB_GETCURSEL, 0, 0);
            if (oi >= 0) SendDlgItemMessageA(dlg, IDC_QC_OP, CB_GETLBTEXT, oi, (LPARAM)op);
            std::string o = op; bool noVal = (o == "IS NULL" || o == "IS NOT NULL"); bool between = (o == "BETWEEN");
            EnableWindow(GetDlgItem(dlg, IDC_QC_VAL), !noVal);
            EnableWindow(GetDlgItem(dlg, IDC_QC_VAL2), between);
            return TRUE;
        }
        if (id == IDOK) {
            char col[160] = {0}, op[32] = {0}, conn[16] = {0}, v1[512] = {0}, v2[512] = {0};
            int ci = (int)SendDlgItemMessageA(dlg, IDC_QC_COL, CB_GETCURSEL, 0, 0); if (ci >= 0) SendDlgItemMessageA(dlg, IDC_QC_COL, CB_GETLBTEXT, ci, (LPARAM)col);
            int oi = (int)SendDlgItemMessageA(dlg, IDC_QC_OP, CB_GETCURSEL, 0, 0);  if (oi >= 0) SendDlgItemMessageA(dlg, IDC_QC_OP, CB_GETLBTEXT, oi, (LPARAM)op);
            int ni = (int)SendDlgItemMessageA(dlg, IDC_QC_CONN, CB_GETCURSEL, 0, 0); if (ni >= 0) SendDlgItemMessageA(dlg, IDC_QC_CONN, CB_GETLBTEXT, ni, (LPARAM)conn);
            GetDlgItemTextA(dlg, IDC_QC_VAL, v1, sizeof(v1)); GetDlgItemTextA(dlg, IDC_QC_VAL2, v2, sizeof(v2));
            if (col[0] == 0) { MessageBoxA(dlg, "Pick a column.", "Condition", MB_OK | MB_ICONINFORMATION); return TRUE; }
            std::string o = op, cond = std::string(col) + " ";
            if (o == "IS NULL" || o == "IS NOT NULL") cond += o;
            else if (o == "BETWEEN") cond += "BETWEEN " + qbQuote(v1) + " AND " + qbQuote(v2);
            else if (o == "IN") cond += "IN " + std::string(v1[0] ? v1 : "()");
            else cond += o + " " + qbQuote(v1);
            g_qbCondResult = cond; g_qbCondConn = conn;
            EndDialog(dlg, 1); return TRUE;
        }
        if (id == IDCANCEL) { EndDialog(dlg, 0); return TRUE; }
        break;
    }
    }
    return FALSE;
}
static void qbAddCondition(HWND dlgBuilder)
{
    if (g_qbCols.empty()) { MessageBoxA(dlgBuilder, "Select a table first.", "Condition", MB_OK | MB_ICONINFORMATION); return; }
    g_qbCondResult.clear();
    if (DialogBoxA(GetModuleHandleA(nullptr), MAKEINTRESOURCEA(IDD_QBCOND), dlgBuilder, QCondProc) == 1 && !g_qbCondResult.empty()) {
        char cur[4096] = {0}; GetDlgItemTextA(dlgBuilder, IDC_QB_WHERE, cur, sizeof(cur));
        std::string w = cur; size_t a = w.find_first_not_of(" \t");
        if (a == std::string::npos) w.clear(); else w = w.substr(a);
        std::string nw = w.empty() ? g_qbCondResult : (w + " " + g_qbCondConn + " " + g_qbCondResult);
        SetDlgItemTextA(dlgBuilder, IDC_QB_WHERE, nw.c_str());   // EN_CHANGE rebuilds the SQL
    }
}
static INT_PTR CALLBACK QBuildProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_INITDIALOG: {
        HWND lv = GetDlgItem(dlg, IDC_QB_COLS);
        ListView_SetExtendedListViewStyle(lv, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT);
        LVCOLUMNA col = {0}; col.mask = LVCF_TEXT | LVCF_WIDTH; col.cx = 224; col.pszText = (LPSTR)"Column";
        ListView_InsertColumn(lv, 0, &col);
        QueryResult t = g_db.execute("SELECT table_name FROM user_tables ORDER BY table_name");
        if (t.ok) for (auto &row : t.rows) if (!row.empty())
            SendDlgItemMessageA(dlg, IDC_QB_TABLE, CB_ADDSTRING, 0, (LPARAM)row[0].c_str());
        if (SendDlgItemMessageA(dlg, IDC_QB_TABLE, CB_GETCOUNT, 0, 0) > 0) {
            SendDlgItemMessageA(dlg, IDC_QB_TABLE, CB_SETCURSEL, 0, 0);
            char tb[160] = {0}; SendDlgItemMessageA(dlg, IDC_QB_TABLE, CB_GETLBTEXT, 0, (LPARAM)tb);
            qbLoadColumns(dlg, tb);
        } else qbBuildSql(dlg);
        return TRUE;
    }
    case WM_NOTIFY: {
        NMHDR *nh = (NMHDR *)lp;
        if (nh->idFrom == IDC_QB_COLS && nh->code == LVN_ITEMCHANGED) {
            NMLISTVIEW *nv = (NMLISTVIEW *)lp;
            if (nv->uChanged & LVIF_STATE) qbBuildSql(dlg);
        }
        return TRUE;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp), code = HIWORD(wp);
        if (id == IDC_QB_TABLE && code == CBN_SELCHANGE) {
            int ti = (int)SendDlgItemMessageA(dlg, IDC_QB_TABLE, CB_GETCURSEL, 0, 0);
            char tb[160] = {0}; if (ti >= 0) SendDlgItemMessageA(dlg, IDC_QB_TABLE, CB_GETLBTEXT, ti, (LPARAM)tb);
            qbLoadColumns(dlg, tb); return TRUE;
        }
        if (id == IDC_QB_DISTINCT) { qbBuildSql(dlg); return TRUE; }
        if (id == IDC_QB_ADDCOND) { qbAddCondition(dlg); return TRUE; }
        if (id == IDC_QB_WHERE && code == EN_CHANGE) { qbBuildSql(dlg); return TRUE; }
        if (id == IDC_QB_ALL || id == IDC_QB_NONE) {
            HWND lv = GetDlgItem(dlg, IDC_QB_COLS); int n = ListView_GetItemCount(lv);
            for (int i = 0; i < n; ++i) ListView_SetCheckState(lv, i, id == IDC_QB_ALL);
            qbBuildSql(dlg); return TRUE;
        }
        if (id == IDOK) {
            char sql[8192] = {0}; GetDlgItemTextA(dlg, IDC_QB_SQL, sql, sizeof(sql));
            g_qbResultSql = sql; EndDialog(dlg, 1); return TRUE;
        }
        if (id == IDCANCEL) { EndDialog(dlg, 0); return TRUE; }
        break;
    }
    }
    return FALSE;
}
static void showQueryBuilder(HWND hwnd)
{
    if (!g_db.isConnected()) { setStatus("Connect first to use the query builder."); return; }
    g_qbResultSql.clear();
    if (DialogBoxA((HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE),
                   MAKEINTRESOURCEA(IDD_QBUILD), hwnd, QBuildProc) == 1 && !g_qbResultSql.empty()) {
        if (g_hEdit) { SetFocus(g_hEdit); SendMessageA(g_hEdit, EM_REPLACESEL, TRUE, (LPARAM)g_qbResultSql.c_str()); }
        setStatus("Query inserted into the editor.");
    }
}

// Launch the standalone Data Explorer (DPDataExplorer.exe), kept as a separate
// program so this tool stays untouched. It lives in the same folder as this exe.
static void showExplorer(HWND hwnd)
{
    char path[MAX_PATH] = {0};
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    std::string exe = path;
    size_t slash = exe.find_last_of("\\/");
    std::string dir = (slash == std::string::npos) ? std::string() : exe.substr(0, slash + 1);
    std::string target = dir + "DPDataExplorer.exe";
    HINSTANCE r = ShellExecuteA(hwnd, "open", target.c_str(), nullptr, dir.c_str(), SW_SHOWNORMAL);
    if ((INT_PTR)r <= 32)
        MessageBoxA(hwnd,
            "Could not start DPDataExplorer.exe.\n\nMake sure it was built and sits in the same folder as this program.",
            "Data Explorer", MB_OK | MB_ICONWARNING);
}

// Resolve a dialog "Source" combo (index 0 = current result, else a saved sheet).
static const QueryResult &sourceFromCombo(HWND dlg, int comboId)
{
    int s = (int)SendDlgItemMessageA(dlg, comboId, CB_GETCURSEL, 0, 0);
    if (s >= 1 && (s - 1) < (int)g_datasets.size()) return g_datasets[s - 1].data;
    return g_lastResult;
}
// Fill the chart Category/Value combos from a source dataset.
static void chartFillColumns(HWND dlg, const QueryResult &src)
{
    SendDlgItemMessageA(dlg, IDC_CH_CAT, CB_RESETCONTENT, 0, 0);
    SendDlgItemMessageA(dlg, IDC_CH_VAL, CB_RESETCONTENT, 0, 0);
    int firstNum = -1;
    for (size_t c = 0; c < src.columns.size(); ++c) {
        SendDlgItemMessageA(dlg, IDC_CH_CAT, CB_ADDSTRING, 0, (LPARAM)src.columns[c].c_str());
        SendDlgItemMessageA(dlg, IDC_CH_VAL, CB_ADDSTRING, 0, (LPARAM)src.columns[c].c_str());
        if (firstNum < 0 && !src.rows.empty() &&
            c < src.rows[0].size() && looksNumeric(src.rows[0][c]))
            firstNum = (int)c;
    }
    SendDlgItemMessageA(dlg, IDC_CH_CAT, CB_SETCURSEL, 0, 0);
    SendDlgItemMessageA(dlg, IDC_CH_VAL, CB_SETCURSEL, firstNum >= 0 ? firstNum : 0, 0);
}

static INT_PTR CALLBACK ChartProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG: {
        HWND src = GetDlgItem(dlg, IDC_CH_SRC);
        SendMessageA(src, CB_ADDSTRING, 0, (LPARAM)"Current result");
        for (auto &d : g_datasets)
            SendMessageA(src, CB_ADDSTRING, 0, (LPARAM)d.name.c_str());
        SendMessageA(src, CB_SETCURSEL, 0, 0);

        const char *types[] = { "Bar", "Line", "Pie", "Scatter", "Area" };
        for (auto *t : types)
            SendDlgItemMessageA(dlg, IDC_CH_TYPE, CB_ADDSTRING, 0, (LPARAM)t);
        SendDlgItemMessageA(dlg, IDC_CH_TYPE, CB_SETCURSEL, 0, 0);
        chartFillColumns(dlg, sourceFromCombo(dlg, IDC_CH_SRC));
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_CH_SRC && HIWORD(wp) == CBN_SELCHANGE) {
            chartFillColumns(dlg, sourceFromCombo(dlg, IDC_CH_SRC));
            return TRUE;
        }
        if (LOWORD(wp) == IDOK) {
            const QueryResult &R = sourceFromCombo(dlg, IDC_CH_SRC);
            int type = (int)SendDlgItemMessageA(dlg, IDC_CH_TYPE, CB_GETCURSEL, 0, 0);
            int cat  = (int)SendDlgItemMessageA(dlg, IDC_CH_CAT,  CB_GETCURSEL, 0, 0);
            int val  = (int)SendDlgItemMessageA(dlg, IDC_CH_VAL,  CB_GETCURSEL, 0, 0);
            if (cat < 0 || val < 0 || R.columns.empty()) { EndDialog(dlg, IDCANCEL); return TRUE; }
            ChartSpec *s = new ChartSpec();
            s->type = type;
            s->title = "Chart: " + R.columns[val] + " by " + R.columns[cat];
            for (auto &row : R.rows) {
                std::string lab = (cat < (int)row.size()) ? row[cat] : "";
                double v  = (val < (int)row.size()) ? atof(row[val].c_str()) : 0.0;
                double xn = (cat < (int)row.size()) ? atof(row[cat].c_str()) : 0.0;
                s->labels.push_back(lab);
                s->values.push_back(v);
                s->xnum.push_back(xn);
            }
            EndDialog(dlg, IDOK);
            openChartWindow(s);
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

static void showChartDialog(HWND hwnd)
{
    if (g_lastResult.columns.empty() && g_datasets.empty()) {
        setStatus("Run a query or save a sheet first - no data to chart."); return;
    }
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE);
    DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_CHART), hwnd, ChartProc);
}

static void showHelp(HWND hwnd)
{
    std::string h =
"DPSQLStudio - Help & FAQ\r\n"
"================================================================\r\n"
"A free, lightweight SQL client for Oracle Database.\r\n"
"by Dhiraj Kumar Pathak\r\n"
"\r\n"
"DPSQLStudio is an independent tool and is not affiliated with\r\n"
"Oracle.  Oracle is a trademark of Oracle and/or its affiliates.\r\n"
"\r\n"
"---------------------------------------------------------------\r\n"
"GETTING STARTED\r\n"
"---------------------------------------------------------------\r\n"
"Q: Do I need the Oracle client? (first connect asks for it)\r\n"
"   To CONNECT, yes - the free 64-bit Oracle Instant Client\r\n"
"   ('Basic Light' is enough).  It is NOT bundled: download it\r\n"
"   once from oracle.com, unzip it, and point DPSQLStudio at the\r\n"
"   folder that holds oci.dll (the prompt's 'Yes' button, or\r\n"
"   Tools > Oracle Client Folder).  Editing and formatting SQL\r\n"
"   work without it - only connecting needs it.\r\n"
"\r\n"
"Q: How do I connect?\r\n"
"   File > Connect.  For an Oracle Cloud wallet, Browse to the\r\n"
"   unzipped wallet folder and pick the TNS name (e.g. *_high),\r\n"
"   then enter your user and password.  For a normal database,\r\n"
"   fill host / port / service instead.\r\n"
"\r\n"
"Q: How do I save a connection?\r\n"
"   In the Connect dialog, tick 'Save', name it, and (optionally)\r\n"
"   'Save password'.  Saved connections reappear next time.\r\n"
"\r\n"
"---------------------------------------------------------------\r\n"
"RUNNING SQL\r\n"
"---------------------------------------------------------------\r\n"
"Q: How do I run a statement?\r\n"
"   F5  = run the statement at the cursor.\r\n"
"   Ctrl+Enter = run the current line.\r\n"
"   F8  = run the WHOLE tab as a script (multiple statements).\r\n"
"\r\n"
"Q: How are statements separated?\r\n"
"   By ';'.  PL/SQL blocks (BEGIN..END;, CREATE PROCEDURE, etc.)\r\n"
"   are kept whole - end them with a line containing only '/'.\r\n"
"\r\n"
"Q: My INSERT/UPDATE did not save. Why?\r\n"
"   Make sure Query > Autocommit is ON (it is by default), or\r\n"
"   run Query > Commit after your changes.\r\n"
"\r\n"
"Q: How do I see DBMS_OUTPUT?\r\n"
"   Query > Show DBMS_OUTPUT pane.  A panel appears below the\r\n"
"   grid; drag its top edge to resize it.\r\n"
"\r\n"
"---------------------------------------------------------------\r\n"
"BROWSING OBJECTS\r\n"
"---------------------------------------------------------------\r\n"
"Q: The object tree is empty.\r\n"
"   It loads on demand. Type in the filter box at the top-left\r\n"
"   (e.g. EMP, or % for everything).  Matches are fetched live.\r\n"
"\r\n"
"Q: A new table I created does not show.\r\n"
"   Click the green Refresh button on the toolbar, or right-click\r\n"
"   a category > Refresh, or just re-type the filter.\r\n"
"\r\n"
"Q: How do I see a table's columns or its DDL?\r\n"
"   Select it and press F4 (Describe), or right-click > Extract DDL.\r\n"
"   Right-click also has Indexes, Constraints and Dependencies.\r\n"
"\r\n"
"Q: Can I run a query with parameters?\r\n"
"   Yes - put :name placeholders in your SQL and use Query > Run\r\n"
"   with Parameters (Ctrl+Shift+R).  You're prompted for each;\r\n"
"   type NULL for null, or =expr for a raw expression (=SYSDATE).\r\n"
"\r\n"
"Q: Are there DBA-style monitors?\r\n"
"   Tools > Active Sessions and Tools > Locks / Blocking run live\r\n"
"   queries on v$session (needs the privilege to see those views).\r\n"
"\r\n"
"---------------------------------------------------------------\r\n"
"RESULTS, EXPORT, CHARTS\r\n"
"---------------------------------------------------------------\r\n"
"Q: How do I export results?\r\n"
"   Right-click the grid > Export to... (CSV, Spreadsheet, JSON, XML,\r\n"
"   HTML), or use Data > Export Result.\r\n"
"\r\n"
"Q: How do I import a CSV or spreadsheet file into a table?\r\n"
"   Data > Import CSV / Spreadsheet into Table.  Pick a .csv/.txt (the\r\n"
"   delimiter is auto-detected) or a .xlsx workbook (first sheet);\r\n"
"   columns are matched by name and the rows inserted (empty=NULL).\r\n"
"   If the table doesn't exist you can create it from the headers.\r\n"
"\r\n"
"Q: How do I make a chart?\r\n"
"   Run a query, then Data > Chart Result.  Pick a type (Bar,\r\n"
"   Line, Pie, Scatter, Area) and the X / Y columns.\r\n"
"\r\n"
"Q: What is a BLOB / how do I see an image?\r\n"
"   Image columns show as [BLOB n bytes].  Double-click the cell\r\n"
"   to open the image viewer.\r\n"
"\r\n"
"Q: VLOOKUP and Pivot?\r\n"
"   Save results as a sheet (Data > Save Result as Sheet), then\r\n"
"   use Data > VLOOKUP or Pivot to combine/summarize datasets.\r\n"
"\r\n"
"---------------------------------------------------------------\r\n"
"EDITOR\r\n"
"---------------------------------------------------------------\r\n"
"Q: Auto-complete?\r\n"
"   Press Ctrl+Space.  After FROM/JOIN it suggests tables; after\r\n"
"   SELECT/WHERE it suggests columns of the query's tables.\r\n"
"   Enter accepts, Esc cancels.\r\n"
"\r\n"
"Q: Find text / jump to a line?\r\n"
"   Ctrl+F finds text (in the editor, or the grid when it is\r\n"
"   focused); F3 repeats the search.  Ctrl+H opens Find & Replace\r\n"
"   (Replace / Replace All, optional Match case).  Ctrl+G jumps to\r\n"
"   a line.  The current line's number is highlighted in the gutter.\r\n"
"\r\n"
"Q: Other editor tricks?\r\n"
"   Ctrl+Shift+C cycles case; keywords auto-UPPERCASE and are\r\n"
"   highlighted (toggle in Preferences).  SQL History is under\r\n"
"   Query > SQL History.\r\n"
"\r\n"
"Q: Type the same text into many lines at once (column editing)?\r\n"
"   Press Alt+C to switch the editor into COLUMN select mode (the\r\n"
"   status bar confirms it).  Drag straight down the lines to mark a\r\n"
"   column block, then just type - every character lands on all the\r\n"
"   selected lines at once, so you can type a word or spaces across\r\n"
"   them.  For a whole phrase in one go, right-click > Insert text in\r\n"
"   column (all lines)... and type it into the prompt.  Press Alt+C\r\n"
"   again (or Esc) to switch back to normal row selection.  Short\r\n"
"   lines are padded so the text lines up on every row.\r\n"
"\r\n"
"Q: Tabs and recent files?\r\n"
"   Ctrl+T opens a tab, Ctrl+W closes it, and you can DRAG a tab\r\n"
"   left/right to reorder.  File > Recent Files lists the last\r\n"
"   files you opened or saved.\r\n"
"\r\n"
"---------------------------------------------------------------\r\n"
"EDITING DATA IN THE GRID\r\n"
"---------------------------------------------------------------\r\n"
"Q: Can I edit values directly in the results?\r\n"
"   Yes - for a single-table query that includes its key, double-\r\n"
"   click a cell to edit it.  Changes are applied by ROWID.  Use\r\n"
"   Commit (F6) / Rollback (F7) unless Autocommit is on.\r\n"
"\r\n"
"Q: Add or delete rows?\r\n"
"   Right-click the grid > Insert row / Delete row(s).  With\r\n"
"   'Expert insert form' on (Preferences), or via a table's\r\n"
"   right-click > Insert row (form), you get a column-by-column\r\n"
"   form that reads PK / FK / identity info from the dictionary.\r\n"
"\r\n"
"Q: Copy rows out quickly?\r\n"
"   Right-click the grid > Copy cell, Copy row(s) as CSV, or\r\n"
"   Copy row(s) as INSERT.  Click a header to sort.  To reorder a\r\n"
"   column, right-click the header (or a cell) > Move column left /\r\n"
"   right; you can also drag a header sideways onto another column.\r\n"
"   Right-click also has Column statistics (count, distinct, min,\r\n"
"   max, average, median for the column).\r\n"
"\r\n"
"---------------------------------------------------------------\r\n"
"COMPARE / HIERARCHY / SHEETS\r\n"
"---------------------------------------------------------------\r\n"
"Q: Compare two datasets?\r\n"
"   Save each as a Sheet, then Data > Compare Datasets.  Pick one\r\n"
"   or more key columns on each side.  Modes: value variance,\r\n"
"   changed cells, A-only, B-only, both, union, duplicate keys.\r\n"
"   Options: ignore case/spaces in keys; variance join = Left /\r\n"
"   Inner / Full; and Variance can diff SEVERAL value columns at\r\n"
"   once.  Set modes end with a TOTAL line.\r\n"
"\r\n"
"Q: Explore a parent/child hierarchy?\r\n"
"   Data > Hierarchy Explorer.  Choose the id and parent-id\r\n"
"   columns; walk children, parents, or a whole subtree, with\r\n"
"   indented output and cycle/scope handling.\r\n"
"\r\n"
"Q: Manage saved sheets?\r\n"
"   Data > Manage Local Sheets to view, rename, or delete the\r\n"
"   datasets you've saved.  Pivot/VLOOKUP results are captured as\r\n"
"   temporary sheets automatically (rename one to keep it).\r\n"
"\r\n"
"Q: How do I change the theme / dark mode?\r\n"
"   Tools > Preferences > Theme.  14 themes including Dark (VS),\r\n"
"   Dracula, Nord, Monokai, Solarized, One Dark, Gruvbox, Material\r\n"
"   Ocean, GitHub Light and High Contrast.\r\n"
"\r\n"
"Q: Is there an ER / relationship diagram?\r\n"
"   Yes.  Tools > ER Diagram (schema) draws all tables and their\r\n"
"   foreign-key links; or right-click a table > ER diagram (this\r\n"
"   table + related) for a focused view.  Drag boxes to arrange,\r\n"
"   drag the canvas to pan, Ctrl+S to save the diagram as an image.\r\n"
"\r\n"
"Q: An XMLType column shows blank or won't display - why?\r\n"
"   OCI fetches columns as text, and raw XMLType can't be read that\r\n"
"   way.  Right-click the table in the tree > Generate XML-safe\r\n"
"   SELECT: it wraps each XMLType column in XMLSERIALIZE(... AS\r\n"
"   CLOB) so the XML comes back as readable text.  Run the result.\r\n"
"\r\n"
"Q: What does this SQL do? (plain-English explanation)\r\n"
"   Put the caret in a statement and press Ctrl+Shift+E (or Query >\r\n"
"   Explain in Plain English).  A readable breakdown - statement\r\n"
"   type, columns, joins, filters, sorting, row limits and warnings\r\n"
"   for things like a DELETE with no WHERE - appears in Messages.\r\n"
"\r\n"
"Q: Reusable SQL snippets?\r\n"
"   Query > Snippets lists saved snippets (click to insert at the\r\n"
"   caret).  Query > Save Selection as Snippet stores one in your\r\n"
"   workspace's 'snippets' folder.\r\n"
"\r\n"
"Q: Colour-code a connection (e.g. red for prod)?\r\n"
"   Tools > Connection Color tints the connection box in the status\r\n"
"   bar so you can tell environments apart.  It's remembered.\r\n"
"\r\n"
"---------------------------------------------------------------\r\n"
"KEYBOARD SHORTCUTS\r\n"
"---------------------------------------------------------------\r\n"
"   F5            Execute statement\r\n"
"   Ctrl+Enter    Execute current line\r\n"
"   F8            Run whole tab as script\r\n"
"   Ctrl+Space    Auto-complete\r\n"
"   F4            Describe selected table\r\n"
"   Ctrl+F  Find        F3   Find Next     Ctrl+G  Go to Line\r\n"
"   F6      Commit      F7   Rollback\r\n"
"   Ctrl+T  New tab     Ctrl+W  Close tab  (drag tabs to reorder)\r\n"
"   Ctrl+O  Open file   Ctrl+S  Save\r\n"
"   Ctrl+Shift+C  Cycle case     F1       This help\r\n";
    showTextViewer(hwnd, "DPSQLStudio - Help & FAQ", h);
}

static INT_PTR CALLBACK BlobInsProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG: {
        g_blobInsBytes.clear();
        std::string tbl = selectedObjectName();
        SetDlgItemTextA(dlg, IDC_BI_TABLE, tbl.c_str());
        SetDlgItemTextA(dlg, IDC_BI_COL, "");
        SetDlgItemTextA(dlg, IDC_BI_STATUS, "No image loaded.");
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_BI_LOAD) {
            char path[MAX_PATH] = "";
            OPENFILENAMEA ofn; ZeroMemory(&ofn, sizeof(ofn));
            ofn.lStructSize = sizeof(ofn); ofn.hwndOwner = dlg;
            ofn.lpstrFilter = "Images\0*.png;*.jpg;*.jpeg;*.gif;*.bmp\0All files\0*.*\0";
            ofn.lpstrFile = path; ofn.nMaxFile = MAX_PATH;
            ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
            if (GetOpenFileNameA(&ofn)) {
                if (loadFileBytes(path, g_blobInsBytes)) {
                    char s[64]; wsprintfA(s, "Loaded %d bytes from file.", (int)g_blobInsBytes.size());
                    SetDlgItemTextA(dlg, IDC_BI_STATUS, s);
                } else SetDlgItemTextA(dlg, IDC_BI_STATUS, "Could not read file.");
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_BI_PASTE) {
            if (clipboardImagePng(g_blobInsBytes)) {
                char s[64]; wsprintfA(s, "Pasted %d bytes (PNG) from clipboard.", (int)g_blobInsBytes.size());
                SetDlgItemTextA(dlg, IDC_BI_STATUS, s);
            } else SetDlgItemTextA(dlg, IDC_BI_STATUS, "No image on the clipboard.");
            return TRUE;
        }
        if (LOWORD(wp) == IDOK) {
            char tbl[128] = "", col[128] = "", whr[256] = "";
            GetDlgItemTextA(dlg, IDC_BI_TABLE, tbl, sizeof(tbl));
            GetDlgItemTextA(dlg, IDC_BI_COL,   col, sizeof(col));
            GetDlgItemTextA(dlg, IDC_BI_WHERE, whr, sizeof(whr));
            bool upd = (IsDlgButtonChecked(dlg, IDC_BI_UPD) == BST_CHECKED);
            if (!tbl[0] || !col[0]) { MessageBoxA(dlg, "Enter table and BLOB column.", "Image", MB_ICONWARNING); return TRUE; }
            if (g_blobInsBytes.empty()) { MessageBoxA(dlg, "Load or paste an image first.", "Image", MB_ICONWARNING); return TRUE; }
            std::string sql;
            if (upd) {
                sql = "UPDATE " + std::string(tbl) + " SET " + col + " = :img";
                if (whr[0]) sql += " WHERE " + std::string(whr);
            } else {
                sql = "INSERT INTO " + std::string(tbl) + " (" + col + ") VALUES (:img)";
            }
            bool ok = g_db.execWithBlob(sql, g_blobInsBytes);
            if (ok) {
                int aff = g_db.lastAffected();
                char m[256];
                wsprintfA(m, "%s\r\n%d row(s) affected.  Image size: %d bytes.",
                          aff > 0 ? "Image saved successfully." :
                          "Statement ran, but NO rows changed (check your WHERE).",
                          aff, (int)g_blobInsBytes.size());
                MessageBoxA(dlg, m, "Insert / Paste Image",
                            aff > 0 ? MB_ICONINFORMATION : MB_ICONWARNING);
                setStatus(("Image: " + std::to_string(aff) + " row(s) affected.").c_str());
                if (aff > 0) EndDialog(dlg, IDOK);   // keep open if nothing changed
            } else {
                MessageBoxA(dlg, ("Failed: " + g_db.lastError()).c_str(), "Image", MB_ICONERROR);
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

static void showBlobInsert(HWND hwnd)
{
    if (!g_db.isConnected()) { setStatus("Connect first."); return; }
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE);
    DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_BLOBINS), hwnd, BlobInsProc);
}

// ---- Pretty-printing for XML / JSON CLOBs (display only) -----------------
static std::string toCrlf(const std::string &s)
{
    std::string o; o.reserve(s.size() + s.size() / 16 + 8);
    for (char c : s) { if (c == '\r') continue; if (c == '\n') o += "\r\n"; else o += c; }
    return o;
}
static std::string stripCr(const std::string &s)
{
    std::string o; o.reserve(s.size());
    for (char c : s) if (c != '\r') o += c;
    return o;
}
static bool looksLikeXml(const std::string &s)
{
    size_t i = 0; while (i < s.size() && isspace((unsigned char)s[i])) i++;
    return i < s.size() && s[i] == '<';
}
static bool looksLikeJson(const std::string &s)
{
    size_t i = 0; while (i < s.size() && isspace((unsigned char)s[i])) i++;
    return i < s.size() && (s[i] == '{' || s[i] == '[');
}

// Heuristic indenting XML formatter (for readability, not validation).
// Leaf elements keep their text inline: <author>Gambardella, Matthew</author>.
static std::string formatXml(const std::string &in)
{
    std::string out; int depth = 0; size_t i = 0, n = in.size();
    bool lastOpen = false;      // previous token was an opening (container) tag
    bool inlineText = false;    // we just appended a text node right after an open tag
    auto indent = [&](int d){ for (int k = 0; k < d; ++k) out += "  "; };
    while (i < n) {
        if (in[i] == '<') {
            size_t j = i + 1; bool inq = false; char q = 0;
            while (j < n && (in[j] != '>' || inq)) {
                if (inq) { if (in[j] == q) inq = false; }
                else if (in[j] == '"' || in[j] == '\'') { inq = true; q = in[j]; }
                ++j;
            }
            size_t end = (j < n) ? j + 1 : n;
            std::string tag = in.substr(i, end - i);
            bool closing = tag.size() > 1 && tag[1] == '/';
            bool decl    = tag.size() > 1 && (tag[1] == '?' || tag[1] == '!');
            bool selfcl  = tag.size() > 2 && tag[tag.size() - 2] == '/';
            if (closing) {
                if (depth > 0) depth--;
                if (inlineText) { out += tag; }                 // <t>text</t> on one line
                else { if (!out.empty()) { out += "\n"; indent(depth); } out += tag; }
            } else {
                if (!out.empty()) { out += "\n"; indent(depth); }
                out += tag;
                if (!decl && !selfcl) depth++;
            }
            lastOpen = (!closing && !decl && !selfcl);
            inlineText = false;
            i = end;
        } else {
            size_t j = i; std::string text;
            while (j < n && in[j] != '<') text += in[j++];
            size_t a = text.find_first_not_of(" \t\r\n");
            size_t b = text.find_last_not_of(" \t\r\n");
            if (a != std::string::npos) {
                std::string t = text.substr(a, b - a + 1);
                if (lastOpen) { out += t; inlineText = true; }  // inline after an open tag
                else { out += "\n"; indent(depth); out += t; inlineText = false; }
            }
            lastOpen = false;
            i = j;
        }
    }
    return out;
}

// Minimal JSON pretty-printer (respects strings and escapes).
static std::string formatJson(const std::string &in)
{
    std::string out; int depth = 0; bool inStr = false, esc = false;
    auto newline = [&](int d){ out += "\n"; for (int k = 0; k < d; ++k) out += "  "; };
    for (char c : in) {
        if (inStr) {
            out += c;
            if (esc) esc = false; else if (c == '\\') esc = true; else if (c == '"') inStr = false;
            continue;
        }
        if (isspace((unsigned char)c)) continue;                // drop existing whitespace
        switch (c) {
            case '"': inStr = true; out += c; break;
            case '{': case '[': out += c; newline(++depth); break;
            case '}': case ']': if (depth > 0) depth--; newline(depth); out += c; break;
            case ',': out += c; newline(depth); break;
            case ':': out += ": "; break;
            default:  out += c;
        }
    }
    return out;
}

// Format CLOB text for display: pretty-print XML/JSON, else leave content as-is.
// Always returned with CRLF endings so the Win32 multiline edit shows line breaks.
static std::string formatForDisplay(const std::string &raw)
{
    std::string body = stripCr(raw);
    if (looksLikeXml(body))  return toCrlf(formatXml(body));
    if (looksLikeJson(body)) return toCrlf(formatJson(body));
    return toCrlf(body);
}
static std::string g_clobShown;        // exactly what we put in the editor (modal, 1 at a time)

// ---- CLOB / text editor (edit one cell, update by ROWID) ----------------
struct ClobCtx { std::string table, col, rowid, text; };

static INT_PTR CALLBACK ClobEditProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_INITDIALOG: {
        SetWindowLongPtr(dlg, GWLP_USERDATA, (LONG_PTR)lp);
        ClobCtx *c = (ClobCtx *)lp;
        g_clobShown = formatForDisplay(c->text);     // pretty-print XML/JSON for viewing
        SetDlgItemTextA(dlg, IDC_CE_EDIT, g_clobShown.c_str());
        std::string t = "Edit " + c->col + (c->rowid.empty() ? "  (read-only)" : "");
        SetWindowTextA(dlg, t.c_str());
        return TRUE;
    }
    case WM_SIZE: {
        RECT rc; GetClientRect(dlg, &rc);
        MoveWindow(GetDlgItem(dlg, IDC_CE_EDIT), 8, 8, rc.right - 16, rc.bottom - 40, TRUE);
        MoveWindow(GetDlgItem(dlg, IDOK),     rc.right - 108, rc.bottom - 26, 50, 18, TRUE);
        MoveWindow(GetDlgItem(dlg, IDCANCEL), rc.right - 54,  rc.bottom - 26, 50, 18, TRUE);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            ClobCtx *c = (ClobCtx *)GetWindowLongPtr(dlg, GWLP_USERDATA);
            if (!c || c->rowid.empty() || c->table.empty()) {
                std::string why = "This text can't be saved.\n\n";
                why += "table = '" + (c ? c->table : std::string()) + "'\n";
                why += "ROWID = '" + (c ? c->rowid : std::string()) + "'\n\n";
                why += "Both must be non-empty. ROWID is captured only for a simple\n"
                       "single-table SELECT (no joins or expression columns).";
                MessageBoxA(dlg, why.c_str(), "Edit", MB_ICONWARNING);
                return TRUE;
            }
            int len = GetWindowTextLengthA(GetDlgItem(dlg, IDC_CE_EDIT));
            std::vector<char> buf(len + 1, 0);
            GetDlgItemTextA(dlg, IDC_CE_EDIT, buf.data(), len + 1);
            std::string val(buf.data());
            if (val == g_clobShown) { EndDialog(dlg, IDCANCEL); return TRUE; }  // viewed, not edited
            std::string sql = "UPDATE " + c->table + " SET " + c->col +
                              " = :txt WHERE ROWID = '" + c->rowid + "'";
            if (deferredClob(sql, stripCr(val))) {
                if (g_db.lastAffected() > 0) {
                    MessageBoxA(dlg, (std::to_string(g_db.lastAffected()) +
                        " row(s) updated. Re-run the query to refresh.").c_str(),
                        "Edit", MB_ICONINFORMATION);
                    g_pendingRefresh = true;
                    EndDialog(dlg, IDOK);
                } else {
                    MessageBoxA(dlg, ("0 rows updated - the row could not be matched.\n\n"
                        "SQL that ran:\n" + sql).c_str(), "Edit", MB_ICONWARNING);
                }
            } else {
                MessageBoxA(dlg, ("Failed: " + g_db.lastError() +
                    "\n\nSQL that ran:\n" + sql).c_str(), "Edit", MB_ICONERROR);
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

static void showClobEditor(HWND hwnd, ClobCtx ctx)
{
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE);
    DialogBoxParamA(hInst, MAKEINTRESOURCEA(IDD_CLOBEDIT), hwnd, ClobEditProc, (LPARAM)&ctx);
}

static int findColumn(const QueryResult &q, const std::string &col)
{
    for (size_t i = 0; i < q.columns.size(); ++i) if (q.columns[i] == col) return (int)i;
    return -1;
}

// ---- VLOOKUP engine: multi-key match with selectable join mode ----
enum { VL_ALL = 0, VL_MATCHED, VL_NOTMATCHED, VL_MATCHESONLY };

// Build a composite key string from selected columns of a row.
static std::string compositeKey(const std::vector<std::string> &row,
                                const std::vector<int> &keys)
{
    std::string k;
    for (size_t i = 0; i < keys.size(); ++i) {
        if (i) k += '\x1f';                       // unit separator, won't collide
        int c = keys[i];
        k += (c >= 0 && c < (int)row.size()) ? row[c] : "";
    }
    return k;
}

static QueryResult computeVlookup(const QueryResult &base, const QueryResult &look,
                                  const std::vector<int> &baseKeys,
                                  const std::vector<int> &lookKeys,
                                  int mode)
{
    QueryResult r; r.ok = true; r.isSelect = true;
    r.columns = base.columns;

    // Which lookup columns to append: all except the ones used as keys.
    std::vector<int> bring;
    for (int c = 0; c < (int)look.columns.size(); ++c) {
        bool isKey = false;
        for (int k : lookKeys) if (k == c) { isKey = true; break; }
        if (!isKey) { r.columns.push_back(look.columns[c]); bring.push_back(c); }
    }

    // Index lookup rows by composite key.
    std::unordered_map<std::string, const std::vector<std::string>*> idx;
    for (const auto &row : look.rows)
        idx.emplace(compositeKey(row, lookKeys), &row);

    for (const auto &brow : base.rows) {
        std::string key = compositeKey(brow, baseKeys);
        auto it = idx.find(key);
        bool matched = (it != idx.end());

        if (mode == VL_MATCHED && !matched) continue;       // inner join
        if (mode == VL_MATCHESONLY && !matched) continue;   // semi join (exists)
        if (mode == VL_NOTMATCHED && matched) continue;     // anti join (not exists)

        std::vector<std::string> out = brow;
        if (mode != VL_NOTMATCHED && mode != VL_MATCHESONLY) {
            for (int lc : bring) {
                if (matched && lc < (int)it->second->size()) out.push_back((*it->second)[lc]);
                else out.push_back("");
            }
        }
        r.rows.push_back(out);
    }
    // Matches-only / not-matched show just the base columns (existence check).
    if (mode == VL_MATCHESONLY || mode == VL_NOTMATCHED)
        r.columns = base.columns;

    const char *tag = mode == VL_ALL ? "all" : mode == VL_MATCHED ? "matched"
                    : mode == VL_NOTMATCHED ? "not matched" : "matches";
    r.message = "Special Report from Local Dataset - " +
                std::to_string(r.rows.size()) + " row(s) (VLOOKUP - " + tag + ")";
    return r;
}

// ---- PIVOT engine: cross-tab rowField x colField, aggregating valField ----
enum { AGG_SUM = 0, AGG_COUNT, AGG_AVG, AGG_MIN, AGG_MAX };

static QueryResult computePivot(const QueryResult &q, int rowI, int colI,
                                int valI, int agg)
{
    struct Acc { double sum = 0, mn = 0, mx = 0; long cnt = 0; bool has = false; };
    std::map<std::string, int> rowIdx, colIdx;
    std::vector<std::string> rowKeys, colKeys;
    std::map<std::pair<int,int>, Acc> cells;

    auto getIdx = [](std::map<std::string,int> &m, std::vector<std::string> &keys,
                     const std::string &k) {
        auto it = m.find(k);
        if (it != m.end()) return it->second;
        int id = (int)keys.size(); keys.push_back(k); m[k] = id; return id;
    };

    for (const auto &row : q.rows) {
        std::string rk = (rowI < (int)row.size()) ? row[rowI] : "";
        std::string ck = (colI < (int)row.size()) ? row[colI] : "";
        std::string vs = (valI < (int)row.size()) ? row[valI] : "";
        int ri = getIdx(rowIdx, rowKeys, rk);
        int ci = getIdx(colIdx, colKeys, ck);
        Acc &a = cells[{ri, ci}];
        double v = atof(vs.c_str());
        if (!a.has) { a.sum = v; a.mn = v; a.mx = v; a.cnt = 1; a.has = true; }
        else { a.sum += v; if (v < a.mn) a.mn = v; if (v > a.mx) a.mx = v; a.cnt++; }
    }

    QueryResult r; r.ok = true; r.isSelect = true;
    r.columns.push_back(q.columns[rowI]);
    for (auto &ck : colKeys) r.columns.push_back(ck);

    for (size_t ri = 0; ri < rowKeys.size(); ++ri) {
        std::vector<std::string> out;
        out.push_back(rowKeys[ri]);
        for (size_t ci = 0; ci < colKeys.size(); ++ci) {
            auto it = cells.find({(int)ri, (int)ci});
            if (it == cells.end()) { out.push_back(""); continue; }
            const Acc &a = it->second;
            double val = 0;
            switch (agg) {
                case AGG_SUM:   val = a.sum; break;
                case AGG_COUNT: val = (double)a.cnt; break;
                case AGG_AVG:   val = a.cnt ? a.sum / a.cnt : 0; break;
                case AGG_MIN:   val = a.mn; break;
                case AGG_MAX:   val = a.mx; break;
            }
            char buf[64]; snprintf(buf, sizeof(buf), "%g", val);
            out.push_back(buf);
        }
        r.rows.push_back(out);
    }
    r.message = std::to_string(r.rows.size()) + " row(s) (PIVOT)";
    return r;
}

// ---- dialogs ----
static void fillComboWithColumns(HWND dlg, int ctrl, const QueryResult &q)
{
    SendDlgItemMessageA(dlg, ctrl, CB_RESETCONTENT, 0, 0);
    for (auto &c : q.columns)
        SendDlgItemMessageA(dlg, ctrl, CB_ADDSTRING, 0, (LPARAM)c.c_str());
    SendDlgItemMessageA(dlg, ctrl, CB_SETCURSEL, 0, 0);
}

static QueryResult *datasetByIndex(int i)
{
    if (i < 0 || i >= (int)g_datasets.size()) return nullptr;
    return &g_datasets[i].data;
}

// Fill a list box with a dataset's column names.
static void fillListBoxColumns(HWND dlg, int ctrl, const QueryResult &q)
{
    SendDlgItemMessageA(dlg, ctrl, LB_RESETCONTENT, 0, 0);
    for (auto &c : q.columns)
        SendDlgItemMessageA(dlg, ctrl, LB_ADDSTRING, 0, (LPARAM)c.c_str());
}

// Show up to 50 rows of a dataset in a preview ListView.
static void populatePreview(HWND dlg, int ctrl, const QueryResult &q)
{
    HWND lv = GetDlgItem(dlg, ctrl);
    ListView_DeleteAllItems(lv);
    while (ListView_DeleteColumn(lv, 0)) {}        // clear old columns
    for (size_t c = 0; c < q.columns.size(); ++c) {
        LVCOLUMNA col; ZeroMemory(&col, sizeof(col));
        col.mask = LVCF_TEXT | LVCF_WIDTH;
        col.cx = 80;
        col.pszText = (LPSTR)q.columns[c].c_str();
        ListView_InsertColumn(lv, (int)c, &col);
    }
    int show = (int)q.rows.size(); if (show > 50) show = 50;
    for (int row = 0; row < show; ++row) {
        LVITEMA it; ZeroMemory(&it, sizeof(it));
        it.mask = LVIF_TEXT; it.iItem = row;
        it.pszText = q.rows[row].empty() ? (LPSTR)"" : (LPSTR)q.rows[row][0].c_str();
        ListView_InsertItem(lv, &it);
        for (size_t c = 1; c < q.rows[row].size(); ++c)
            ListView_SetItemText(lv, row, (int)c, (LPSTR)q.rows[row][c].c_str());
    }
}

// Selected indices in a multi-select list box (top-to-bottom order).
static std::vector<int> selectedItems(HWND dlg, int ctrl)
{
    std::vector<int> out;
    int n = (int)SendDlgItemMessageA(dlg, ctrl, LB_GETSELCOUNT, 0, 0);
    if (n <= 0) return out;
    out.resize(n);
    SendDlgItemMessageA(dlg, ctrl, LB_GETSELITEMS, n, (LPARAM)out.data());
    return out;
}

// Reposition VLOOKUP controls to fill the (resizable) dialog client area.
static void layoutVlookup(HWND dlg)
{
    RECT rc; GetClientRect(dlg, &rc);
    int W = rc.right, H = rc.bottom;
    int m = 10;
    int colW = (W - 3 * m) / 2;
    int lX = m, rX = m + colW + m;

    auto mv = [&](int id, int x, int y, int w, int h) {
        MoveWindow(GetDlgItem(dlg, id), x, y, w, h, TRUE);
    };
    // labels (row above each control) - height 12 so 9pt text isn't clipped
    mv(IDC_VL_L_BASE,    lX, 4,  colW, 12);
    mv(IDC_VL_L_LOOKUP,  rX, 4,  colW, 12);
    // top combos (closed height ~21px, so they occupy ~18..39)
    mv(IDC_VL_BASE,   lX, 18, colW, 240);
    mv(IDC_VL_LOOKUP, rX, 18, colW, 240);
    // key labels - pushed to 44 so they clear the combos above
    mv(IDC_VL_L_BASEKEY, lX, 44, colW, 12);
    mv(IDC_VL_L_LOOKKEY, rX, 44, colW, 12);
    // key lists
    mv(IDC_VL_BASEKEY, lX, 58, colW, 74);
    mv(IDC_VL_LOOKKEY, rX, 58, colW, 74);
    // preview labels + previews fill the middle down to the button row
    int prevTop = 150, prevBottom = H - 52, prevH = prevBottom - prevTop;
    if (prevH < 60) prevH = 60;
    mv(IDC_VL_L_PREVB, lX, prevTop - 14, colW, 12);
    mv(IDC_VL_L_PREVL, rX, prevTop - 14, colW, 12);
    mv(IDC_VL_PREVBASE, lX, prevTop, colW, prevH);
    mv(IDC_VL_PREVLOOK, rX, prevTop, colW, prevH);
    // bottom row: mode + buttons
    mv(IDC_VL_L_RESULT, lX, H - 40, 42, 12);
    mv(IDC_VL_MODE, lX + 46, H - 43, 180, 200);
    mv(IDOK,     W - 2 * 60 - m, H - 26, 56, 18);
    mv(IDCANCEL, W - 60 - m,     H - 26, 56, 18);
    InvalidateRect(dlg, nullptr, TRUE);
}

static INT_PTR CALLBACK VlookupProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lParam)
{
    switch (msg) {
    case WM_INITDIALOG: {
        for (auto &d : g_datasets) {
            SendDlgItemMessageA(dlg, IDC_VL_BASE,   CB_ADDSTRING, 0, (LPARAM)d.name.c_str());
            SendDlgItemMessageA(dlg, IDC_VL_LOOKUP, CB_ADDSTRING, 0, (LPARAM)d.name.c_str());
        }
        SendDlgItemMessageA(dlg, IDC_VL_BASE,   CB_SETCURSEL, 0, 0);
        SendDlgItemMessageA(dlg, IDC_VL_LOOKUP, CB_SETCURSEL, g_datasets.size() > 1 ? 1 : 0, 0);
        for (auto m : { "All base rows (left)", "Matched only (inner)",
                        "Not matched (not exists)", "Matches only (exists)" })
            SendDlgItemMessageA(dlg, IDC_VL_MODE, CB_ADDSTRING, 0, (LPARAM)m);
        SendDlgItemMessageA(dlg, IDC_VL_MODE, CB_SETCURSEL, 0, 0);

        int li = g_datasets.size() > 1 ? 1 : 0;
        fillListBoxColumns(dlg, IDC_VL_BASEKEY, g_datasets[0].data);
        fillListBoxColumns(dlg, IDC_VL_LOOKKEY, g_datasets[li].data);
        populatePreview(dlg, IDC_VL_PREVBASE, g_datasets[0].data);
        populatePreview(dlg, IDC_VL_PREVLOOK, g_datasets[li].data);
        layoutVlookup(dlg);
        return TRUE;
    }
    case WM_SIZE:
        layoutVlookup(dlg);
        return TRUE;
    case WM_GETMINMAXINFO: {
        MINMAXINFO *mmi = (MINMAXINFO *)lParam;
        mmi->ptMinTrackSize.x = 520;
        mmi->ptMinTrackSize.y = 380;
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_VL_BASE && HIWORD(wp) == CBN_SELCHANGE) {
            int i = (int)SendDlgItemMessageA(dlg, IDC_VL_BASE, CB_GETCURSEL, 0, 0);
            if (datasetByIndex(i)) {
                fillListBoxColumns(dlg, IDC_VL_BASEKEY, *datasetByIndex(i));
                populatePreview(dlg, IDC_VL_PREVBASE, *datasetByIndex(i));
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDC_VL_LOOKUP && HIWORD(wp) == CBN_SELCHANGE) {
            int i = (int)SendDlgItemMessageA(dlg, IDC_VL_LOOKUP, CB_GETCURSEL, 0, 0);
            if (datasetByIndex(i)) {
                fillListBoxColumns(dlg, IDC_VL_LOOKKEY, *datasetByIndex(i));
                populatePreview(dlg, IDC_VL_PREVLOOK, *datasetByIndex(i));
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDOK) {
            int bi = (int)SendDlgItemMessageA(dlg, IDC_VL_BASE,   CB_GETCURSEL, 0, 0);
            int li = (int)SendDlgItemMessageA(dlg, IDC_VL_LOOKUP, CB_GETCURSEL, 0, 0);
            int md = (int)SendDlgItemMessageA(dlg, IDC_VL_MODE,   CB_GETCURSEL, 0, 0);
            std::vector<int> bk = selectedItems(dlg, IDC_VL_BASEKEY);
            std::vector<int> lk = selectedItems(dlg, IDC_VL_LOOKKEY);
            if (bk.empty() || lk.empty()) {
                MessageBoxA(dlg, "Select at least one key column on each side.",
                            "VLOOKUP", MB_ICONINFORMATION);
                return TRUE;
            }
            if (bk.size() != lk.size()) {
                MessageBoxA(dlg, "Pick the same number of key columns on both sides "
                                 "(they match in order).", "VLOOKUP", MB_ICONINFORMATION);
                return TRUE;
            }
            if (datasetByIndex(bi) && datasetByIndex(li)) {
                QueryResult r = computeVlookup(*datasetByIndex(bi), *datasetByIndex(li),
                                               bk, lk, md);
                showComputedResult(r);
                captureTempSheet("VLOOKUP (temp)", r);
            }
            EndDialog(dlg, IDOK); return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

static INT_PTR CALLBACK PivotProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG:
        for (auto &d : g_datasets)
            SendDlgItemMessageA(dlg, IDC_PV_DS, CB_ADDSTRING, 0, (LPARAM)d.name.c_str());
        SendDlgItemMessageA(dlg, IDC_PV_DS, CB_SETCURSEL, 0, 0);
        for (auto a : { "Sum","Count","Avg","Min","Max" })
            SendDlgItemMessageA(dlg, IDC_PV_AGG, CB_ADDSTRING, 0, (LPARAM)a);
        SendDlgItemMessageA(dlg, IDC_PV_AGG, CB_SETCURSEL, 0, 0);
        if (!g_datasets.empty()) {
            fillComboWithColumns(dlg, IDC_PV_ROW, g_datasets[0].data);
            fillComboWithColumns(dlg, IDC_PV_COL, g_datasets[0].data);
            fillComboWithColumns(dlg, IDC_PV_VAL, g_datasets[0].data);
        }
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_PV_DS && HIWORD(wp) == CBN_SELCHANGE) {
            int i = (int)SendDlgItemMessageA(dlg, IDC_PV_DS, CB_GETCURSEL, 0, 0);
            if (datasetByIndex(i)) {
                fillComboWithColumns(dlg, IDC_PV_ROW, *datasetByIndex(i));
                fillComboWithColumns(dlg, IDC_PV_COL, *datasetByIndex(i));
                fillComboWithColumns(dlg, IDC_PV_VAL, *datasetByIndex(i));
            }
            return TRUE;
        }
        if (LOWORD(wp) == IDOK) {
            int di = (int)SendDlgItemMessageA(dlg, IDC_PV_DS,  CB_GETCURSEL, 0, 0);
            int rr = (int)SendDlgItemMessageA(dlg, IDC_PV_ROW, CB_GETCURSEL, 0, 0);
            int cc = (int)SendDlgItemMessageA(dlg, IDC_PV_COL, CB_GETCURSEL, 0, 0);
            int vv = (int)SendDlgItemMessageA(dlg, IDC_PV_VAL, CB_GETCURSEL, 0, 0);
            int ag = (int)SendDlgItemMessageA(dlg, IDC_PV_AGG, CB_GETCURSEL, 0, 0);
            if (datasetByIndex(di)) {
                QueryResult r = computePivot(*datasetByIndex(di), rr, cc, vv, ag);
                showComputedResult(r);
                captureTempSheet("Pivot (temp)", r);
            }
            EndDialog(dlg, IDOK); return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

static void doVlookup(HWND hwnd)
{
    if (g_datasets.size() < 2) {
        MessageBoxA(hwnd, "Capture at least two datasets first (Data > Save as Dataset A/B/C).",
                    "VLOOKUP", MB_ICONINFORMATION);
        return;
    }
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE);
    DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_VLOOKUP), hwnd, VlookupProc);
}

static void doPivot(HWND hwnd)
{
    if (g_datasets.empty()) {
        MessageBoxA(hwnd, "Capture a dataset first (Data > Save as Dataset A/B/C).",
                    "Pivot", MB_ICONINFORMATION);
        return;
    }
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE);
    DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_PIVOT), hwnd, PivotProc);
}

// ---- Compare two datasets side-by-side (difference / variance) -----------
static std::string cmpNum(double v)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "%.6g", v);   // compact, no trailing-zero noise
    return std::string(buf);
}

// Comparison modes (index matches the dialog's Mode dropdown).
enum {
    CM_VARIANCE = 0,   // key + value: A, B, DIFF (B-A), %VAR, TOTAL
    CM_CHANGED  = 1,   // matched keys, all common columns: KEY, COLUMN, A, B (cells that differ)
    CM_A_ONLY   = 2,   // keys in A but not B (A minus B)  -> A's rows
    CM_B_ONLY   = 3,   // keys in B but not A (B minus A)  -> B's rows
    CM_BOTH     = 4,   // keys in both (intersect)          -> A's matched rows
    CM_UNION    = 5,   // all distinct keys with a SOURCE marker (A only / B only / Both)
    CM_DUP_A    = 6    // duplicate keys within A (data-quality): KEY, COUNT
};

static std::string cmpColName(const QueryResult &q, int idx, const char *dflt)
{
    return (idx >= 0 && idx < (int)q.columns.size()) ? q.columns[idx] : std::string(dflt);
}

// Compare datasets A and B on one or more key columns, in one of several modes.
// aKeys/bKeys must have the same count (matched in order). aVal/bVal: variance only.
static QueryResult computeCompare(const QueryResult &A, const std::vector<int> &aKeys, const std::vector<int> &aVals,
                                  const QueryResult &B, const std::vector<int> &bKeys, const std::vector<int> &bVals,
                                  int mode, bool normKeys = false, int joinType = 0)
{
    QueryResult r; r.ok = true;
    auto compKey = [normKeys](const std::vector<std::string> &row, const std::vector<int> &keys) {
        std::string k;
        for (size_t i = 0; i < keys.size(); ++i) {
            if (i) k += '\x01';
            int c = keys[i];
            if (c >= 0 && c < (int)row.size()) {
                std::string v = row[c];
                if (normKeys) {                         // case/space-insensitive matching
                    size_t a = v.find_first_not_of(" \t");
                    size_t b = v.find_last_not_of(" \t");
                    v = (a == std::string::npos) ? std::string() : v.substr(a, b - a + 1);
                    for (char &ch : v) ch = (char)toupper((unsigned char)ch);
                }
                k += v;
            }
        }
        return k;
    };
    auto dispKey = [](const std::vector<std::string> &row, const std::vector<int> &keys) {
        std::string k;
        for (size_t i = 0; i < keys.size(); ++i) {
            if (i) k += " | ";
            int c = keys[i];
            if (c >= 0 && c < (int)row.size()) k += row[c];
        }
        return k;
    };
    auto keyName = [](const QueryResult &q, const std::vector<int> &keys) {
        std::string n;
        for (size_t i = 0; i < keys.size(); ++i) {
            if (i) n += "+";
            int c = keys[i];
            n += (c >= 0 && c < (int)q.columns.size()) ? q.columns[c] : "KEY";
        }
        return n.empty() ? std::string("KEY") : n;
    };
    std::string kn = keyName(A, aKeys);

    if (mode == CM_VARIANCE) {
        size_t nv = aVals.size() < bVals.size() ? aVals.size() : bVals.size();
        if (nv == 0) { r.ok = false; r.message = "Variance needs at least one value column on each side."; return r; }
        r.columns.push_back(kn);
        for (size_t v = 0; v < nv; ++v) {
            std::string an = cmpColName(A, aVals[v], "A");
            r.columns.push_back(an + " (A)");
            r.columns.push_back(cmpColName(B, bVals[v], "B") + " (B)");
            r.columns.push_back(an + " DIFF");
            r.columns.push_back(an + " %VAR");
        }
        // For each value column, map key -> B value (first occurrence).
        std::vector<std::unordered_map<std::string, std::string>> bmaps(nv);
        for (auto &row : B.rows) {
            std::string k = compKey(row, bKeys);
            for (size_t v = 0; v < nv; ++v)
                if (!bmaps[v].count(k))
                    bmaps[v][k] = (bVals[v] >= 0 && bVals[v] < (int)row.size()) ? row[bVals[v]] : "";
        }
        std::vector<double> sumA(nv, 0), sumB(nv, 0), sumD(nv, 0);
        int matched = 0, unmatched = 0, bOnly = 0;
        for (auto &row : A.rows) {
            std::string k = compKey(row, aKeys);
            bool has = bmaps[0].count(k) != 0;          // bmaps[0] holds every B key
            if (joinType == 1 && !has) continue;        // Inner: only keys present in both
            if (has) ++matched; else ++unmatched;
            std::vector<std::string> out; out.push_back(dispKey(row, aKeys));
            for (size_t v = 0; v < nv; ++v) {
                std::string av = (aVals[v] >= 0 && aVals[v] < (int)row.size()) ? row[aVals[v]] : "";
                std::string bv = has ? bmaps[v][k] : "";
                double a = atof(av.c_str()), b = has ? atof(bv.c_str()) : 0.0, d = b - a;
                sumA[v] += a; sumB[v] += b; sumD[v] += d;
                out.push_back(av);
                out.push_back(has ? bv : "(no match)");
                out.push_back(cmpNum(d));
                out.push_back(a != 0.0 ? cmpNum(d / a * 100.0) + "%" : "");
            }
            r.rows.push_back(out);
        }
        if (joinType == 2) {                            // Full: add B keys missing from A
            std::set<std::string> aSet, seenB;
            for (auto &row : A.rows) aSet.insert(compKey(row, aKeys));
            for (auto &row : B.rows) {
                std::string k = compKey(row, bKeys);
                if (aSet.count(k) || seenB.count(k)) continue;
                seenB.insert(k);
                std::vector<std::string> out; out.push_back(dispKey(row, bKeys));
                for (size_t v = 0; v < nv; ++v) {
                    std::string bv = (bVals[v] >= 0 && bVals[v] < (int)row.size()) ? row[bVals[v]] : "";
                    double b = atof(bv.c_str());
                    sumB[v] += b; sumD[v] += b;
                    out.push_back("(no match)"); out.push_back(bv); out.push_back(cmpNum(b)); out.push_back("");
                }
                ++bOnly;
                r.rows.push_back(out);
            }
        }
        std::vector<std::string> tot; tot.push_back("TOTAL");
        for (size_t v = 0; v < nv; ++v) {
            tot.push_back(cmpNum(sumA[v])); tot.push_back(cmpNum(sumB[v]));
            tot.push_back(cmpNum(sumD[v])); tot.push_back("");
        }
        r.rows.push_back(tot);
        const char *jt = (joinType == 1) ? "inner" : (joinType == 2) ? "full" : "left";
        r.message = "Variance (" + std::string(jt) + ", " + std::to_string(nv) + " value col" +
                    (nv > 1 ? "s" : "") + "): " + std::to_string(matched) + " matched, " +
                    std::to_string(unmatched) + " A-only" +
                    (joinType == 2 ? (", " + std::to_string(bOnly) + " B-only") : "") + ".";
        return r;
    }

    std::unordered_map<std::string, const std::vector<std::string>*> bByKey, aByKey;
    for (auto &row : B.rows) { std::string k = compKey(row, bKeys); if (!bByKey.count(k)) bByKey[k] = &row; }
    for (auto &row : A.rows) { std::string k = compKey(row, aKeys); if (!aByKey.count(k)) aByKey[k] = &row; }

    if (mode == CM_A_ONLY) {
        r.columns = A.columns;
        for (auto &row : A.rows) if (!bByKey.count(compKey(row, aKeys))) r.rows.push_back(row);
        size_t n = r.rows.size();
        std::vector<std::string> tot(A.columns.size(), "");
        if (!tot.empty()) tot[0] = "TOTAL: " + std::to_string(n) + " row(s)";
        r.rows.push_back(tot);
        r.message = "In A only (A minus B): " + std::to_string(n) + " rows.";
        return r;
    }
    if (mode == CM_B_ONLY) {
        r.columns = B.columns;
        for (auto &row : B.rows) if (!aByKey.count(compKey(row, bKeys))) r.rows.push_back(row);
        size_t n = r.rows.size();
        std::vector<std::string> tot(B.columns.size(), "");
        if (!tot.empty()) tot[0] = "TOTAL: " + std::to_string(n) + " row(s)";
        r.rows.push_back(tot);
        r.message = "In B only (B minus A): " + std::to_string(n) + " rows.";
        return r;
    }
    if (mode == CM_BOTH) {
        r.columns = A.columns;
        for (auto &row : A.rows) if (bByKey.count(compKey(row, aKeys))) r.rows.push_back(row);
        size_t n = r.rows.size();
        std::vector<std::string> tot(A.columns.size(), "");
        if (!tot.empty()) tot[0] = "TOTAL: " + std::to_string(n) + " row(s)";
        r.rows.push_back(tot);
        r.message = "In both (intersect): " + std::to_string(n) + " A rows.";
        return r;
    }
    if (mode == CM_UNION) {
        r.columns = { kn, "SOURCE" };
        std::set<std::string> seen;
        for (auto &row : A.rows) {
            std::string k = compKey(row, aKeys); if (seen.count(k)) continue; seen.insert(k);
            r.rows.push_back({ dispKey(row, aKeys), bByKey.count(k) ? "Both" : "A only" });
        }
        for (auto &row : B.rows) {
            std::string k = compKey(row, bKeys); if (seen.count(k)) continue; seen.insert(k);
            r.rows.push_back({ dispKey(row, bKeys), "B only" });
        }
        r.rows.push_back({ "TOTAL", std::to_string(r.rows.size()) + " keys" });
        r.message = "Union: " + std::to_string(r.rows.size() - 1) + " distinct keys.";
        return r;
    }
    if (mode == CM_DUP_A) {
        r.columns = { kn, "COUNT" };
        std::map<std::string, int> cnt; std::map<std::string, std::string> disp; std::vector<std::string> order;
        for (auto &row : A.rows) {
            std::string k = compKey(row, aKeys);
            if (!cnt.count(k)) { order.push_back(k); disp[k] = dispKey(row, aKeys); }
            cnt[k]++;
        }
        for (auto &k : order) if (cnt[k] > 1) r.rows.push_back({ disp[k], std::to_string(cnt[k]) });
        size_t n = r.rows.size();
        r.rows.push_back({ "TOTAL", std::to_string(n) + " dup keys" });
        r.message = "Duplicate keys in A: " + std::to_string(n) + " key(s) repeat.";
        return r;
    }
    // CM_CHANGED: compare cells across columns common to both (by name), for matched keys.
    std::set<int> aKeySet(aKeys.begin(), aKeys.end());
    std::map<std::string, int> bcol;
    for (int i = 0; i < (int)B.columns.size(); ++i) bcol[B.columns[i]] = i;
    std::vector<std::pair<int,int>> common;            // (A col idx, B col idx)
    for (int i = 0; i < (int)A.columns.size(); ++i) {
        if (aKeySet.count(i)) continue;                // don't diff the key columns
        auto it = bcol.find(A.columns[i]);
        if (it != bcol.end()) common.push_back({ i, it->second });
    }
    r.columns = { kn, "COLUMN", "A VALUE", "B VALUE" };
    int diffs = 0;
    for (auto &arow : A.rows) {
        std::string k = compKey(arow, aKeys);
        auto bit = bByKey.find(k); if (bit == bByKey.end()) continue;
        const std::vector<std::string> &brow = *bit->second;
        std::string disp = dispKey(arow, aKeys);
        for (auto &pr : common) {
            std::string av = (pr.first  < (int)arow.size()) ? arow[pr.first]  : "";
            std::string bv = (pr.second < (int)brow.size()) ? brow[pr.second] : "";
            if (av != bv) { r.rows.push_back({ disp, A.columns[pr.first], av, bv }); ++diffs; }
        }
    }
    if (common.empty())
        r.message = "Changed cells: A and B share no non-key columns by name - nothing to diff.";
    else
        r.message = "Changed cells: " + std::to_string(diffs) + " across " +
                    std::to_string(common.size()) + " common column(s).";
    return r;
}

static void cmpFillSrc(HWND dlg, int combo)
{
    SendDlgItemMessageA(dlg, combo, CB_RESETCONTENT, 0, 0);
    SendDlgItemMessageA(dlg, combo, CB_ADDSTRING, 0, (LPARAM)"Current result");
    for (auto &d : g_datasets)
        SendDlgItemMessageA(dlg, combo, CB_ADDSTRING, 0, (LPARAM)d.name.c_str());
}

static INT_PTR CALLBACK CompareProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG: {
        const char *modes[] = {
            "Value variance (key + value, DIFF & %VAR)",
            "Changed cells (matched keys, all common columns)",
            "In A only (A minus B, by key)",
            "In B only (B minus A, by key)",
            "In both (intersect, by key)",
            "All keys (union, with A only / B only / Both)",
            "Duplicate keys in A (count)"
        };
        for (auto *m : modes) SendDlgItemMessageA(dlg, IDC_CMP_MODE, CB_ADDSTRING, 0, (LPARAM)m);
        SendDlgItemMessageA(dlg, IDC_CMP_MODE, CB_SETCURSEL, 0, 0);
        cmpFillSrc(dlg, IDC_CMP_SRCA);
        cmpFillSrc(dlg, IDC_CMP_SRCB);
        SendDlgItemMessageA(dlg, IDC_CMP_SRCA, CB_SETCURSEL, 0, 0);
        SendDlgItemMessageA(dlg, IDC_CMP_SRCB, CB_SETCURSEL, g_datasets.empty() ? 0 : 1, 0);
        const QueryResult &a = sourceFromCombo(dlg, IDC_CMP_SRCA);
        const QueryResult &b = sourceFromCombo(dlg, IDC_CMP_SRCB);
        fillListBoxColumns(dlg, IDC_CMP_KEYA, a); fillListBoxColumns(dlg, IDC_CMP_VALA, a);
        fillListBoxColumns(dlg, IDC_CMP_KEYB, b); fillListBoxColumns(dlg, IDC_CMP_VALB, b);
        SendDlgItemMessageA(dlg, IDC_CMP_JOIN, CB_ADDSTRING, 0, (LPARAM)"Left (all A rows)");
        SendDlgItemMessageA(dlg, IDC_CMP_JOIN, CB_ADDSTRING, 0, (LPARAM)"Inner (matched only)");
        SendDlgItemMessageA(dlg, IDC_CMP_JOIN, CB_ADDSTRING, 0, (LPARAM)"Full (A + B-only)");
        SendDlgItemMessageA(dlg, IDC_CMP_JOIN, CB_SETCURSEL, 0, 0);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_CMP_MODE && HIWORD(wp) == CBN_SELCHANGE) {
            int m = (int)SendDlgItemMessageA(dlg, IDC_CMP_MODE, CB_GETCURSEL, 0, 0);
            BOOL needVal = (m == CM_VARIANCE);   // value columns only matter for variance
            EnableWindow(GetDlgItem(dlg, IDC_CMP_VALA), needVal);
            EnableWindow(GetDlgItem(dlg, IDC_CMP_VALB), needVal);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_CMP_SRCA && HIWORD(wp) == CBN_SELCHANGE) {
            const QueryResult &a = sourceFromCombo(dlg, IDC_CMP_SRCA);
            fillListBoxColumns(dlg, IDC_CMP_KEYA, a); fillListBoxColumns(dlg, IDC_CMP_VALA, a);
            return TRUE;
        }
        if (LOWORD(wp) == IDC_CMP_SRCB && HIWORD(wp) == CBN_SELCHANGE) {
            const QueryResult &b = sourceFromCombo(dlg, IDC_CMP_SRCB);
            fillListBoxColumns(dlg, IDC_CMP_KEYB, b); fillListBoxColumns(dlg, IDC_CMP_VALB, b);
            return TRUE;
        }
        if (LOWORD(wp) == IDOK) {
            const QueryResult &A = sourceFromCombo(dlg, IDC_CMP_SRCA);
            const QueryResult &B = sourceFromCombo(dlg, IDC_CMP_SRCB);
            int mode = (int)SendDlgItemMessageA(dlg, IDC_CMP_MODE, CB_GETCURSEL, 0, 0);
            std::vector<int> aKeys = selectedItems(dlg, IDC_CMP_KEYA);
            std::vector<int> bKeys = selectedItems(dlg, IDC_CMP_KEYB);
            std::vector<int> aVals = selectedItems(dlg, IDC_CMP_VALA);
            std::vector<int> bVals = selectedItems(dlg, IDC_CMP_VALB);
            bool normKeys = (IsDlgButtonChecked(dlg, IDC_CMP_NORM) == BST_CHECKED);
            int joinType = (int)SendDlgItemMessageA(dlg, IDC_CMP_JOIN, CB_GETCURSEL, 0, 0);
            if (joinType < 0) joinType = 0;
            if (A.columns.empty() || B.columns.empty() || aKeys.empty() || bKeys.empty()) {
                MessageBoxA(dlg, "Select at least one key column on each side.", "Compare", MB_ICONINFORMATION);
                return TRUE;
            }
            if (aKeys.size() != bKeys.size()) {
                MessageBoxA(dlg, "Pick the same number of key columns on both sides "
                                 "(they match in order).", "Compare", MB_ICONINFORMATION);
                return TRUE;
            }
            if (mode == CM_VARIANCE) {
                if (aVals.empty() || bVals.empty()) {
                    MessageBoxA(dlg, "Variance needs at least one value column on each side.",
                                "Compare", MB_ICONINFORMATION);
                    return TRUE;
                }
                if (aVals.size() != bVals.size()) {
                    MessageBoxA(dlg, "Pick the same number of value columns on both sides "
                                     "(they match in order).", "Compare", MB_ICONINFORMATION);
                    return TRUE;
                }
            }
            if (A.rows.empty() || B.rows.empty()) {
                MessageBoxA(dlg, "One of the sources has no rows. Pick sources that contain data "
                                 "(run a query or open a Sheet first).", "Compare", MB_ICONINFORMATION);
                return TRUE;
            }
            QueryResult r = computeCompare(A, aKeys, aVals, B, bKeys, bVals, mode, normKeys, joinType);
            EndDialog(dlg, IDOK);
            showComputedResult(r);
            captureTempSheet("Compare (temp)", r);
            setStatus(r.message.c_str());
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

static void doCompare(HWND hwnd)
{
    if (g_lastResult.columns.empty() && g_datasets.empty()) {
        MessageBoxA(hwnd, "Run a query or save at least one Sheet first - Compare needs data on each side.",
                    "Compare", MB_ICONINFORMATION);
        return;
    }
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE);
    DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_COMPARE), hwnd, CompareProc);
}

// ---- Hierarchy Explorer: walk a parent->child tree over extracted data ----
struct HierOpts {
    int  startMode;        // 0 = roots (auto), 1 = specific value
    std::string startVal;  // for specific; composite separated by '|'
    int  direction;        // 0 = top-down (descendants), 1 = bottom-up (ancestors)
    int  maxDepth;
    int  labelCol;         // column to indent (-1 = none)
    bool addLevel, addPath;
};

static QueryResult computeHierarchy(const QueryResult &src,
        const std::vector<int> &childKeys, const std::vector<int> &parentKeys,
        const std::vector<int> &scopeCols, const HierOpts &o)
{
    QueryResult r; r.ok = true;
    int n = (int)src.rows.size();

    auto compose = [&](const std::vector<std::string> &row, const std::vector<int> &cols) {
        std::string s;
        for (size_t i = 0; i < cols.size(); ++i) {
            if (i) s += '\x01';
            int c = cols[i];
            if (c >= 0 && c < (int)row.size()) s += row[c];
        }
        return s;
    };
    auto ownId     = [&](const std::vector<std::string> &row) { return compose(row, childKeys)  + "\x02" + compose(row, scopeCols); };
    auto parentRef = [&](const std::vector<std::string> &row) { return compose(row, parentKeys) + "\x02" + compose(row, scopeCols); };
    auto parentEmpty = [&](const std::vector<std::string> &row) {
        for (int c : parentKeys) if (c >= 0 && c < (int)row.size() && !row[c].empty()) return false;
        return true;
    };
    auto pathDisp = [&](const std::vector<std::string> &row) {
        std::string s;
        for (size_t i = 0; i < childKeys.size(); ++i) {
            if (i) s += '.';
            int c = childKeys[i];
            if (c >= 0 && c < (int)row.size()) s += row[c];
        }
        return s;
    };

    std::unordered_map<std::string, std::vector<int>> children;   // parentRef -> child row indices
    std::unordered_map<std::string, int> byOwn;                   // ownId -> first row index
    std::set<std::string> ownSet;
    for (int i = 0; i < n; ++i) {
        children[parentRef(src.rows[i])].push_back(i);
        std::string oid = ownId(src.rows[i]);
        if (!byOwn.count(oid)) byOwn[oid] = i;
        ownSet.insert(oid);
    }

    if (o.addLevel) r.columns.push_back("LEVEL");
    if (o.addPath)  r.columns.push_back("PATH");
    for (auto &c : src.columns) r.columns.push_back(c);

    int maxLvl = 0, roots = 0, cycles = 0, truncated = 0;

    auto emit = [&](int rowIdx, int level, const std::string &path) {
        if (level > maxLvl) maxLvl = level;
        std::vector<std::string> out;
        if (o.addLevel) out.push_back(std::to_string(level));
        if (o.addPath)  out.push_back(path);
        const std::vector<std::string> &row = src.rows[rowIdx];
        for (int c = 0; c < (int)src.columns.size(); ++c) {
            std::string v = (c < (int)row.size()) ? row[c] : "";
            if (c == o.labelCol) v = std::string((level - 1) * 4, ' ') + v;
            out.push_back(v);
        }
        r.rows.push_back(std::move(out));
    };

    // Resolve start rows.
    std::vector<int> startIdx;
    if (o.startMode == 1 && !o.startVal.empty()) {
        std::string want = o.startVal;
        for (char &ch : want) if (ch == '|') ch = '\x01';   // composite separator
        for (int i = 0; i < n; ++i) if (compose(src.rows[i], childKeys) == want) startIdx.push_back(i);
    } else if (o.direction == 0) {                          // roots (auto) for descendants
        for (int i = 0; i < n; ++i) {
            std::string pr = parentRef(src.rows[i]), oid = ownId(src.rows[i]);
            if (parentEmpty(src.rows[i]) || !ownSet.count(pr) || pr == oid) startIdx.push_back(i);
        }
    } else {                                                // ancestors with no start -> every row
        for (int i = 0; i < n; ++i) startIdx.push_back(i);
    }
    roots = (int)startIdx.size();

    if (o.direction == 0) {
        std::function<void(int,int,const std::string&,std::set<std::string>&)> dfs =
            [&](int idx, int level, const std::string &path, std::set<std::string> &onPath) {
                std::string oid = ownId(src.rows[idx]);
                std::string p2  = path + "/" + pathDisp(src.rows[idx]);
                if (onPath.count(oid)) { ++cycles; return; }
                emit(idx, level, p2);
                if (level >= o.maxDepth) { ++truncated; return; }
                onPath.insert(oid);
                for (int ch : children[oid]) dfs(ch, level + 1, p2, onPath);
                onPath.erase(oid);
            };
        for (int s : startIdx) { std::set<std::string> onPath; dfs(s, 1, "", onPath); }
    } else {
        for (int s : startIdx) {
            std::set<std::string> onPath;
            int idx = s, level = 1; std::string path;
            while (idx >= 0) {
                std::string oid = ownId(src.rows[idx]);
                if (onPath.count(oid)) { ++cycles; break; }
                onPath.insert(oid);
                path = path.empty() ? pathDisp(src.rows[idx]) : (pathDisp(src.rows[idx]) + "/" + path);
                emit(idx, level, "/" + path);
                if (level >= o.maxDepth) { ++truncated; break; }
                std::string pr = parentRef(src.rows[idx]);
                auto it = byOwn.find(pr);
                if (it == byOwn.end() || pr == oid) break;
                idx = it->second; ++level;
            }
        }
    }

    r.message = "Hierarchy: " + std::to_string(r.rows.size()) + " rows, max level " +
                std::to_string(maxLvl) + ", " + std::to_string(roots) + " start node(s)" +
                (cycles ? ", " + std::to_string(cycles) + " cycle(s)" : "") +
                (truncated ? ", " + std::to_string(truncated) + " truncated" : "");
    return r;
}

static void hiFillLabel(HWND dlg, const QueryResult &q)
{
    SendDlgItemMessageA(dlg, IDC_HI_LABEL, CB_RESETCONTENT, 0, 0);
    SendDlgItemMessageA(dlg, IDC_HI_LABEL, CB_ADDSTRING, 0, (LPARAM)"(none)");
    for (auto &c : q.columns) SendDlgItemMessageA(dlg, IDC_HI_LABEL, CB_ADDSTRING, 0, (LPARAM)c.c_str());
    SendDlgItemMessageA(dlg, IDC_HI_LABEL, CB_SETCURSEL, 0, 0);
}
static void hiFillCols(HWND dlg, const QueryResult &q)
{
    fillListBoxColumns(dlg, IDC_HI_CHILD,  q);
    fillListBoxColumns(dlg, IDC_HI_PARENT, q);
    fillListBoxColumns(dlg, IDC_HI_SCOPE,  q);
    hiFillLabel(dlg, q);
}

static INT_PTR CALLBACK HierProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG: {
        cmpFillSrc(dlg, IDC_HI_SRC);
        SendDlgItemMessageA(dlg, IDC_HI_SRC, CB_SETCURSEL, g_datasets.empty() ? 0 : 1, 0);
        for (auto *m : { "Roots (auto)", "Specific value" })
            SendDlgItemMessageA(dlg, IDC_HI_STARTMODE, CB_ADDSTRING, 0, (LPARAM)m);
        SendDlgItemMessageA(dlg, IDC_HI_STARTMODE, CB_SETCURSEL, 0, 0);
        for (auto *m : { "Top-down (descendants)", "Bottom-up (ancestors)" })
            SendDlgItemMessageA(dlg, IDC_HI_DIR, CB_ADDSTRING, 0, (LPARAM)m);
        SendDlgItemMessageA(dlg, IDC_HI_DIR, CB_SETCURSEL, 0, 0);
        SetDlgItemTextA(dlg, IDC_HI_DEPTH, "50");
        CheckDlgButton(dlg, IDC_HI_LEVEL, BST_CHECKED);
        CheckDlgButton(dlg, IDC_HI_PATH,  BST_CHECKED);
        hiFillCols(dlg, sourceFromCombo(dlg, IDC_HI_SRC));
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_HI_SRC && HIWORD(wp) == CBN_SELCHANGE) {
            hiFillCols(dlg, sourceFromCombo(dlg, IDC_HI_SRC));
            return TRUE;
        }
        if (LOWORD(wp) == IDOK) {
            const QueryResult &S = sourceFromCombo(dlg, IDC_HI_SRC);
            std::vector<int> child  = selectedItems(dlg, IDC_HI_CHILD);
            std::vector<int> parent = selectedItems(dlg, IDC_HI_PARENT);
            std::vector<int> scope  = selectedItems(dlg, IDC_HI_SCOPE);
            if (S.columns.empty() || child.empty() || parent.empty()) {
                MessageBoxA(dlg, "Pick a Source, plus at least one Child key and one Parent key column.",
                            "Hierarchy", MB_ICONINFORMATION);
                return TRUE;
            }
            if (child.size() != parent.size()) {
                MessageBoxA(dlg, "Pick the same number of Child and Parent key columns (matched in order).",
                            "Hierarchy", MB_ICONINFORMATION);
                return TRUE;
            }
            HierOpts o;
            o.startMode = (int)SendDlgItemMessageA(dlg, IDC_HI_STARTMODE, CB_GETCURSEL, 0, 0);
            char sv[256] = ""; GetDlgItemTextA(dlg, IDC_HI_STARTVAL, sv, sizeof(sv)); o.startVal = sv;
            o.direction = (int)SendDlgItemMessageA(dlg, IDC_HI_DIR, CB_GETCURSEL, 0, 0);
            char dp[16] = ""; GetDlgItemTextA(dlg, IDC_HI_DEPTH, dp, sizeof(dp));
            o.maxDepth = atoi(dp); if (o.maxDepth < 1) o.maxDepth = 50; if (o.maxDepth > 1000) o.maxDepth = 1000;
            int lab = (int)SendDlgItemMessageA(dlg, IDC_HI_LABEL, CB_GETCURSEL, 0, 0);
            o.labelCol = (lab > 0) ? (lab - 1) : -1;     // 0 = "(none)"
            o.addLevel = (IsDlgButtonChecked(dlg, IDC_HI_LEVEL) == BST_CHECKED);
            o.addPath  = (IsDlgButtonChecked(dlg, IDC_HI_PATH)  == BST_CHECKED);

            QueryResult r = computeHierarchy(S, child, parent, scope, o);
            EndDialog(dlg, IDOK);
            showComputedResult(r);
            captureTempSheet("Hierarchy (temp)", r);
            setStatus(r.message.c_str());
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

static void doHierarchy(HWND hwnd)
{
    if (g_lastResult.columns.empty() && g_datasets.empty()) {
        MessageBoxA(hwnd, "Run a query or save at least one Sheet first - Hierarchy works on extracted data.",
                    "Hierarchy", MB_ICONINFORMATION);
        return;
    }
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE);
    DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_HIER), hwnd, HierProc);
}

// ---- Data Tools: Sort / Filter / Remove duplicates / Group+Subtotal ------
// All operate in memory on the current grid and open the result in a NEW tab.
// The output is a read-only view (rowids / blob bytes are not carried over,
// since rows are transformed), exactly matching "don't touch the original".
static bool dtToNumber(const std::string &s, double &out)
{
    if (s.empty() || s == "(null)") return false;
    char *end = nullptr; out = strtod(s.c_str(), &end);
    return end && *end == '\0';
}
static std::string dtLower(const std::string &s)
{
    std::string o; for (char c : s) o += (char)tolower((unsigned char)c); return o;
}
static QueryResult dtBase(const QueryResult &in)
{
    QueryResult o; o.ok = true; o.isSelect = true;
    o.columns = in.columns; o.colKind.assign(in.columns.size(), 0);
    return o;
}
static QueryResult dtSort(const QueryResult &in, int col, bool asc)
{
    QueryResult o = dtBase(in); o.rows = in.rows;
    bool numeric = true, any = false;
    for (auto &row : in.rows) {
        if (col >= (int)row.size()) continue;
        const std::string &v = row[col];
        if (v.empty() || v == "(null)") continue;
        any = true; double d; if (!dtToNumber(v, d)) { numeric = false; break; }
    }
    numeric = numeric && any;
    std::stable_sort(o.rows.begin(), o.rows.end(),
        [&](const std::vector<std::string> &a, const std::vector<std::string> &b) {
            std::string x = col < (int)a.size() ? a[col] : "";
            std::string y = col < (int)b.size() ? b[col] : "";
            if (numeric) { double dx, dy;
                if (dtToNumber(x, dx) && dtToNumber(y, dy)) return asc ? dx < dy : dx > dy; }
            return asc ? (x < y) : (x > y);
        });
    o.message = std::to_string(o.rows.size()) + " row(s), sorted.";
    return o;
}
static QueryResult dtFilter(const QueryResult &in, int col, int op, const std::string &val)
{
    QueryResult o = dtBase(in);
    std::string vlo = dtLower(val);
    double vn; bool vIsNum = dtToNumber(val, vn);
    for (auto &row : in.rows) {
        std::string cell = col < (int)row.size() ? row[col] : "";
        std::string clo = dtLower(cell);
        double cn; bool cIsNum = dtToNumber(cell, cn);
        bool keep = false;
        switch (op) {
            case 0: keep = (clo == vlo); break;                              // =
            case 1: keep = (clo != vlo); break;                              // !=
            case 2: keep = (clo.find(vlo) != std::string::npos); break;      // contains
            case 3: keep = (cIsNum && vIsNum) ? (cn >  vn) : (cell >  val); break;
            case 4: keep = (cIsNum && vIsNum) ? (cn <  vn) : (cell <  val); break;
            case 5: keep = (cIsNum && vIsNum) ? (cn >= vn) : (cell >= val); break;
            case 6: keep = (cIsNum && vIsNum) ? (cn <= vn) : (cell <= val); break;
        }
        if (keep) o.rows.push_back(row);
    }
    o.message = std::to_string(o.rows.size()) + " row(s) matched.";
    return o;
}
static QueryResult dtDedupe(const QueryResult &in, const std::vector<int> &cols)
{
    QueryResult o = dtBase(in);
    std::set<std::string> seen;
    bool allCols = cols.empty();
    for (auto &row : in.rows) {
        std::string key;
        if (allCols) { for (auto &c : row) { key += c; key += '\x1f'; } }
        else { for (int ci : cols) { key += (ci < (int)row.size() ? row[ci] : ""); key += '\x1f'; } }
        if (seen.insert(key).second) o.rows.push_back(row);
    }
    o.message = std::to_string(o.rows.size()) + " unique row(s).";
    return o;
}
static QueryResult dtGroup(const QueryResult &in, int groupCol, int aggCol, int aggFn)
{
    static const char *fnName[] = { "SUM", "COUNT", "AVG", "MIN", "MAX" };
    QueryResult o; o.ok = true; o.isSelect = true;
    std::string gname = groupCol < (int)in.columns.size() ? in.columns[groupCol] : "GROUP";
    std::string aname = aggCol  < (int)in.columns.size() ? in.columns[aggCol]  : "";
    o.columns.push_back(gname);
    o.columns.push_back(std::string(fnName[aggFn]) + "(" + (aggFn == 1 ? "*" : aname) + ")");
    o.colKind.assign(2, 0);

    struct Acc { double sum = 0, mn = 0, mx = 0; long long cnt = 0, ncnt = 0; bool init = false; };
    std::map<std::string, Acc> groups;
    for (auto &row : in.rows) {
        std::string g = groupCol < (int)row.size() ? row[groupCol] : "";
        Acc &a = groups[g]; a.cnt++;
        if (aggFn != 1) {
            double d; std::string cell = aggCol < (int)row.size() ? row[aggCol] : "";
            if (dtToNumber(cell, d)) {
                if (!a.init) { a.mn = a.mx = d; a.init = true; }
                a.sum += d; a.ncnt++;
                if (d < a.mn) a.mn = d;
                if (d > a.mx) a.mx = d;
            }
        }
    }
    for (auto &kv : groups) {
        const Acc &a = kv.second; std::string out; char buf[64];
        switch (aggFn) {
            case 0: snprintf(buf, sizeof(buf), "%g", a.sum); out = buf; break;
            case 1: out = std::to_string(a.cnt); break;
            case 2: snprintf(buf, sizeof(buf), "%g", a.ncnt ? a.sum / a.ncnt : 0.0); out = buf; break;
            case 3: if (a.init) { snprintf(buf, sizeof(buf), "%g", a.mn); out = buf; } break;
            case 4: if (a.init) { snprintf(buf, sizeof(buf), "%g", a.mx); out = buf; } break;
        }
        o.rows.push_back({ kv.first, out });
    }
    o.message = std::to_string(o.rows.size()) + " group(s).";
    return o;
}

static void openResultInNewTab(const std::string &title, const std::string &comment,
                               const QueryResult &r)
{
    addTab();
    int idx = g_activeTab;
    Tab *t = g_tabs[idx];
    t->title = title;
    updateTabLabel(idx);
    if (!comment.empty()) {
        g_suppressChange = true;
        SetWindowTextA(t->edit, comment.c_str());
        g_suppressChange = false;
    }
    showComputedResult(r);
}

// staged output (computed in the dialog, applied after it closes)
static QueryResult g_dtResult;
static std::string g_dtTitle, g_dtComment;
static bool        g_dtHave = false;

static void dtFillOptions(HWND dlg, int op)
{
    HWND opt = GetDlgItem(dlg, IDC_DT_OPT);
    SendMessageA(opt, CB_RESETCONTENT, 0, 0);
    auto add = [&](const char *s){ SendMessageA(opt, CB_ADDSTRING, 0, (LPARAM)s); };
    bool needVal = false, needCol2 = false, needOpt = true;
    switch (op) {
        case 0: add("Ascending"); add("Descending"); break;
        case 1: add("="); add("!="); add("contains"); add(">"); add("<");
                add(">="); add("<="); needVal = true; break;
        case 2: needOpt = false; break;        // dedupe: columns chosen via the checklist
        case 3: add("SUM"); add("COUNT"); add("AVG"); add("MIN"); add("MAX");
                needCol2 = true; break;
    }
    if (needOpt) SendMessageA(opt, CB_SETCURSEL, 0, 0);
    EnableWindow(opt, needOpt);
    EnableWindow(GetDlgItem(dlg, IDC_DT_VAL),  needVal);
    EnableWindow(GetDlgItem(dlg, IDC_DT_COL2), needCol2);
}

// Columns the user checked in the IDC_DT_COLS list (in column order).
static std::vector<int> dtCheckedCols(HWND dlg)
{
    std::vector<int> v;
    HWND cl = GetDlgItem(dlg, IDC_DT_COLS);
    int n = ListView_GetItemCount(cl);
    for (int i = 0; i < n; ++i)
        if (ListView_GetCheckState(cl, i)) v.push_back(i);
    return v;
}

// Resolve the chosen Data Tools source: index 0 = current result, else a saved sheet.
static const QueryResult &dtSourceData(HWND dlg)
{
    int s = (int)SendMessageA(GetDlgItem(dlg, IDC_DT_SRC), CB_GETCURSEL, 0, 0);
    if (s >= 1 && (s - 1) < (int)g_datasets.size()) return g_datasets[s - 1].data;
    return g_lastResult;
}

// (Re)fill the column checklist and the Agg-column combo from a source dataset.
static void dtPopulateColumns(HWND dlg, const QueryResult &src)
{
    HWND cl = GetDlgItem(dlg, IDC_DT_COLS);
    ListView_DeleteAllItems(cl);
    for (size_t i = 0; i < src.columns.size(); ++i) {
        LVITEMA it; ZeroMemory(&it, sizeof(it));
        it.mask = LVIF_TEXT; it.iItem = (int)i;
        it.pszText = (LPSTR)src.columns[i].c_str();
        ListView_InsertItem(cl, &it);
    }
    if (!src.columns.empty()) ListView_SetCheckState(cl, 0, TRUE);
    HWND c2 = GetDlgItem(dlg, IDC_DT_COL2);
    SendMessageA(c2, CB_RESETCONTENT, 0, 0);
    for (auto &c : src.columns)
        SendMessageA(c2, CB_ADDSTRING, 0, (LPARAM)c.c_str());
    SendMessageA(c2, CB_SETCURSEL, 0, 0);
}

static INT_PTR CALLBACK DataToolsProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG: {
        HWND src = GetDlgItem(dlg, IDC_DT_SRC);
        SendMessageA(src, CB_ADDSTRING, 0, (LPARAM)"Current result");
        for (auto &d : g_datasets)
            SendMessageA(src, CB_ADDSTRING, 0, (LPARAM)d.name.c_str());
        SendMessageA(src, CB_SETCURSEL, 0, 0);

        HWND op = GetDlgItem(dlg, IDC_DT_OP);
        SendMessageA(op, CB_ADDSTRING, 0, (LPARAM)"Sort");
        SendMessageA(op, CB_ADDSTRING, 0, (LPARAM)"Filter rows");
        SendMessageA(op, CB_ADDSTRING, 0, (LPARAM)"Remove duplicates");
        SendMessageA(op, CB_ADDSTRING, 0, (LPARAM)"Group + subtotal");
        SendMessageA(op, CB_SETCURSEL, 0, 0);

        HWND cl = GetDlgItem(dlg, IDC_DT_COLS);    // multi-select column checklist
        ListView_SetExtendedListViewStyle(cl, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT);
        LVCOLUMNA lc; ZeroMemory(&lc, sizeof(lc)); lc.mask = LVCF_WIDTH; lc.cx = 240;
        ListView_InsertColumn(cl, 0, &lc);

        dtPopulateColumns(dlg, dtSourceData(dlg));
        dtFillOptions(dlg, 0);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_DT_SRC && HIWORD(wp) == CBN_SELCHANGE) {
            dtPopulateColumns(dlg, dtSourceData(dlg));   // switch source -> new columns
            return TRUE;
        }
        if (LOWORD(wp) == IDC_DT_OP && HIWORD(wp) == CBN_SELCHANGE) {
            dtFillOptions(dlg, (int)SendMessageA(GetDlgItem(dlg, IDC_DT_OP), CB_GETCURSEL, 0, 0));
            return TRUE;
        }
        if (LOWORD(wp) == IDOK) {
            const QueryResult &src = dtSourceData(dlg);
            int op   = (int)SendMessageA(GetDlgItem(dlg, IDC_DT_OP),   CB_GETCURSEL, 0, 0);
            int opt  = (int)SendMessageA(GetDlgItem(dlg, IDC_DT_OPT),  CB_GETCURSEL, 0, 0);
            int col2 = (int)SendMessageA(GetDlgItem(dlg, IDC_DT_COL2), CB_GETCURSEL, 0, 0);
            std::vector<int> checked = dtCheckedCols(dlg);
            int col = checked.empty() ? 0 : checked[0];
            if (opt < 0) opt = 0;
            char vbuf[512] = ""; GetDlgItemTextA(dlg, IDC_DT_VAL, vbuf, sizeof(vbuf));
            const std::string cn = (col < (int)src.columns.size())
                                   ? src.columns[col] : "";
            switch (op) {
                case 0: g_dtResult = dtSort(src, col, opt == 0);
                        g_dtTitle = "Sort";
                        g_dtComment = "-- Data Tools: sort by " + cn + (opt == 0 ? " ASC" : " DESC"); break;
                case 1: g_dtResult = dtFilter(src, col, opt, vbuf);
                        g_dtTitle = "Filter";
                        g_dtComment = "-- Data Tools: filter " + cn + " " + std::string(vbuf); break;
                case 2: g_dtResult = dtDedupe(src, checked);
                        g_dtTitle = "Dedupe";
                        g_dtComment = std::string("-- Data Tools: remove duplicate rows ") +
                                      (checked.empty() ? "(all columns)" : "(by checked columns)"); break;
                default: g_dtResult = dtGroup(src, col, col2 < 0 ? 0 : col2, opt);
                        g_dtTitle = "Group";
                        g_dtComment = "-- Data Tools: group by " + cn; break;
            }
            g_dtHave = true;
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

static void doDataTools(HWND hwnd)
{
    if (g_lastResult.columns.empty() && g_datasets.empty()) {
        setStatus("Run a query or save a sheet first - no data to transform."); return;
    }
    g_dtHave = false;
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE);
    DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_DATATOOLS), hwnd, DataToolsProc);
    if (g_dtHave) { g_dtHave = false; openResultInNewTab(g_dtTitle, g_dtComment, g_dtResult); }
}

// ---- In-place editing of normal (non-LOB) result cells -------------------
// Double-click a NUMBER/VARCHAR/DATE cell to edit it directly in the grid.
// The value is bound as text and Oracle converts it to the column type, so a
// single helper covers all ordinary columns. Edited cells are shown in bold.
static LRESULT CALLBACK CellEditProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_GETDLGCODE: return DLGC_WANTALLKEYS;          // grab Enter/Esc/Tab
    case WM_KEYDOWN:
        if (w == VK_RETURN) { commitCellEdit(true);  return 0; }
        if (w == VK_ESCAPE) { commitCellEdit(false); return 0; }
        break;
    case WM_CHAR:
        if (w == VK_RETURN || w == VK_ESCAPE) return 0;   // swallow the beep
        break;
    case WM_KILLFOCUS:
        commitCellEdit(true);
        return 0;
    }
    return CallWindowProcA(g_cellEditOld, h, m, w, l);
}

static bool currentIsView();                              // fwd (defined below)
static void beginCellEdit(HWND list, int item, int sub, int colIdx,
                          const std::string &table, const std::string &colName,
                          const std::string &rowid, const std::string &rawValue)
{
    if (g_cellEdit) commitCellEdit(true);                // finish any prior edit
    if (currentIsView()) {
        setStatus("This is a view - only base-table results can be edited.");
        return;
    }
    if (table.empty() || rowid.empty()) {
        setStatus("This cell isn't editable (needs a single-table query with ROWID).");
        return;
    }
    RECT rc;
    if (!ListView_GetSubItemRect(list, item, sub, LVIR_LABEL, &rc)) return;

    g_cellEditList = list;  g_cellEditItem = item;  g_cellEditSub = sub;
    g_cellEditCol  = colIdx; g_cellEditTable = table; g_cellEditColName = colName;
    g_cellEditRowid = rowid; g_cellEditOrig = rawValue;

    g_cellEdit = CreateWindowExA(0, "EDIT", "",
        WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL,
        rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
        list, nullptr, (HINSTANCE)GetWindowLongPtr(list, GWLP_HINSTANCE), nullptr);
    if (!g_cellEdit) return;
    if (g_hUI) SendMessageA(g_cellEdit, WM_SETFONT, (WPARAM)g_hUI, TRUE);
    SetWindowTextA(g_cellEdit, rawValue.c_str());
    SendMessageA(g_cellEdit, EM_SETSEL, 0, -1);
    g_cellEditOld = (WNDPROC)SetWindowLongPtr(g_cellEdit, GWLP_WNDPROC, (LONG_PTR)CellEditProc);
    SetFocus(g_cellEdit);
}

static void commitCellEdit(bool save)
{
    if (!g_cellEdit) return;
    HWND e = g_cellEdit; g_cellEdit = nullptr;           // null first: stop re-entry
    int len = GetWindowTextLengthA(e);
    std::vector<char> buf(len + 1, '\0');
    GetWindowTextA(e, buf.data(), len + 1);
    std::string val(buf.data());
    SetWindowLongPtr(e, GWLP_WNDPROC, (LONG_PTR)g_cellEditOld);
    DestroyWindow(e);
    if (g_cellEditList) SetFocus(g_cellEditList);

    if (!save || val == g_cellEditOrig) return;          // cancelled or unchanged

    // Unsaved new row: stage the value in memory only (no UPDATE - no ROWID yet).
    if (g_newRowActive && g_cellEditItem == g_newRowIndex) {
        int it = g_cellEditItem, c = g_cellEditCol;
        if (it < (int)g_lastResult.rows.size() && c < (int)g_lastResult.rows[it].size())
            g_lastResult.rows[it][c] = val;
        ListView_SetItemText(g_cellEditList, it, g_cellEditSub, (LPSTR)formatNumber(val).c_str());
        g_dirtyCells.insert((long long)it * 100000 + c);
        InvalidateRect(g_cellEditList, nullptr, FALSE);
        setStatus("New row cell set - right-click > Save new row to insert it.");
        return;
    }

    // Normal column: write a literal UPDATE (numbers bare, text quoted) and run
    // it deferred. We do NOT bind via CLOB here - that only suits real CLOB
    // columns and would fail on NUMBER/VARCHAR/DATE columns.
    std::string sql = "UPDATE " + g_cellEditTable + " SET " + g_cellEditColName +
                      " = " + sqlLiteral(val) + " WHERE ROWID = '" + g_cellEditRowid + "'";
    QueryResult r = deferredExec(sql);
    if (r.ok && r.rowsAffected > 0) {
        int it = g_cellEditItem, c = g_cellEditCol;
        if (it < (int)g_lastResult.rows.size() && c < (int)g_lastResult.rows[it].size())
            g_lastResult.rows[it][c] = val;
        std::string shown = formatNumber(val);
        ListView_SetItemText(g_cellEditList, it, g_cellEditSub, (LPSTR)shown.c_str());
        g_dirtyCells.insert((long long)it * 100000 + c);
        InvalidateRect(g_cellEditList, nullptr, FALSE);
        setStatus(("Updated " + g_cellEditColName + " (uncommitted - F6 to commit).").c_str());
    } else if (r.ok) {
        setStatus("0 rows updated - the row could not be matched.");
    } else {
        setStatus(("Update failed: " + r.message).c_str());
    }
}

// Attach (or replace) an image on one row by ROWID - used when a BLOB cell is
// NULL/empty, so the viewer can't open but the user still wants to add a file.
static void attachBlobByRowid(HWND owner, const std::string &table,
                              const std::string &col, const std::string &rowid)
{
    if (table.empty() || rowid.empty()) {
        setStatus("Can't attach here (needs a single-table query with ROWID).");
        return;
    }
    HMENU m = CreatePopupMenu();
    AppendMenuA(m, MF_STRING, 1, "From File...");
    AppendMenuA(m, MF_STRING, 2, "From Clipboard");
    POINT pt; GetCursorPos(&pt);
    SetForegroundWindow(owner);
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_LEFTBUTTON, pt.x, pt.y, 0, owner, nullptr);
    PostMessageA(owner, WM_NULL, 0, 0);
    DestroyMenu(m);

    std::vector<unsigned char> nb;
    if (cmd == 1) {
        char path[MAX_PATH] = "";
        OPENFILENAMEA ofn; ZeroMemory(&ofn, sizeof(ofn));
        ofn.lStructSize = sizeof(ofn); ofn.hwndOwner = owner;
        ofn.lpstrFilter = "Images\0*.png;*.jpg;*.jpeg;*.gif;*.bmp\0All files\0*.*\0";
        ofn.lpstrFile = path; ofn.nMaxFile = MAX_PATH;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
        if (GetOpenFileNameA(&ofn)) loadFileBytes(path, nb);
    } else if (cmd == 2) {
        clipboardImagePng(nb);
    } else return;
    if (nb.empty()) { setStatus("No image loaded."); return; }

    std::string sql = "UPDATE " + table + " SET " + col +
                      " = :img WHERE ROWID = '" + rowid + "'";
    if (deferredBlob(sql, nb)) {
        if (g_db.lastAffected() > 0)
            setStatus((std::to_string(g_db.lastAffected()) +
                       " row(s) updated. Re-run the query to see the image.").c_str());
        else
            setStatus("0 rows updated - the row could not be matched.");
        g_pendingRefresh = (g_db.lastAffected() > 0);
    } else {
        setStatus(("Attach failed: " + g_db.lastError()).c_str());
    }
}

// ---- Insert / delete row helpers -----------------------------------------
// The single table behind the displayed grid (from the SQL that produced it),
// or "" if it isn't a simple single-table query.
static std::string currentSingleTable()
{
    std::string src = g_lastResultSql.empty() ? editorText() : g_lastResultSql;
    std::vector<std::string> tabs = collectTables(toUpper2(src));
    return (tabs.size() == 1) ? tabs[0] : "";
}
// True if the grid carries real ROWIDs (i.e. a live single-table result).
static bool gridHasRowids()
{
    for (auto &r : g_lastResult.rowids) if (!r.empty()) return true;
    return false;
}
// True if the single object behind the grid is a VIEW (not a base table).
// Row insert/update/delete must target base tables only.
static bool currentIsView()
{
    std::string t = currentSingleTable();
    if (t.empty() || g_objCache.size() < 2) return false;
    std::string up = toUpper2(t);
    for (auto &v : g_objCache[1])            // index 1 = Views category
        if (toUpper2(v) == up) return true;
    return false;
}
// Quote a cell value as a SQL literal: empty -> NULL, numeric bare, else '...'.
static std::string sqlLiteral(const std::string &v)
{
    if (v.empty()) return "NULL";
    if (looksNumeric(v)) return v;
    std::string esc; for (char c : v) { esc += c; if (c == '\'') esc += '\''; }
    return "'" + esc + "'";
}

// ---- Expert insert form: a key/sequence-aware INSERT template ------------
static std::string g_insTable, g_insFormText, g_insFormResult;

static std::string trimStr(const std::string &s)
{
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

// Read the table's dictionary metadata and lay out an editable INSERT template.
static void buildInsertForm(const std::string &table)
{
    g_insFormText.clear();
    std::string T = upperStr(table);
    size_t dot = T.find('.');                     // drop schema. prefix if present
    std::string bare = (dot == std::string::npos) ? T : T.substr(dot + 1);
    std::string Te; for (char c : bare) { Te += c; if (c == '\'') Te += '\''; }

    QueryResult cols = g_db.execute(
        "SELECT column_name, data_type, nullable FROM user_tab_columns "
        "WHERE table_name='" + Te + "' ORDER BY column_id");
    if (!cols.ok || cols.rows.empty()) {
        setStatus(("Expert insert: '" + bare + "' has no columns (is it a table?).").c_str());
        return;
    }
    std::set<std::string> pk, ident;
    std::map<std::string, std::string> fk;
    QueryResult pkq = g_db.execute(
        "SELECT cc.column_name FROM user_constraints c "
        "JOIN user_cons_columns cc ON c.constraint_name=cc.constraint_name "
        "WHERE c.table_name='" + Te + "' AND c.constraint_type='P'");
    for (auto &r : pkq.rows) if (!r.empty()) pk.insert(r[0]);
    QueryResult fkq = g_db.execute(
        "SELECT cc.column_name, rc.table_name FROM user_constraints c "
        "JOIN user_cons_columns cc ON c.constraint_name=cc.constraint_name "
        "JOIN user_constraints rc ON c.r_constraint_name=rc.constraint_name "
        "WHERE c.table_name='" + Te + "' AND c.constraint_type='R'");
    for (auto &r : fkq.rows) if (r.size() >= 2) fk[r[0]] = r[1];
    QueryResult idq = g_db.execute(
        "SELECT column_name FROM user_tab_identity_cols WHERE table_name='" + Te + "'");
    if (idq.ok) for (auto &r : idq.rows) if (!r.empty()) ident.insert(r[0]);

    std::string s;
    s += "-- Insert into " + bare + "\r\n";
    s += "-- Edit values after '='.  Blank = NULL/default.  Type NULL for an explicit null.\r\n";
    s += "-- [PK]=primary key  [FK]=foreign key  [SEQ]=identity (auto; left out)  [NOT NULL]=required\r\n\r\n";
    for (auto &r : cols.rows) {
        if (r.empty()) continue;
        std::string name = r[0];
        std::string type = r.size() > 1 ? r[1] : "";
        std::string nul  = r.size() > 2 ? r[2] : "Y";
        std::vector<std::string> tags;
        if (pk.count(name))    tags.push_back("PK");
        if (fk.count(name))    tags.push_back("FK->" + fk[name]);
        if (ident.count(name)) tags.push_back("SEQ");
        if (nul == "N" && !ident.count(name)) tags.push_back("NOT NULL");
        std::string tg; for (size_t i = 0; i < tags.size(); ++i) { if (i) tg += ", "; tg += tags[i]; }
        s += "-- " + name + " : " + type + (tg.empty() ? "" : ("  [" + tg + "]")) + "\r\n";
        if (!ident.count(name)) s += name + " = \r\n";   // identity columns are auto -> comment only
    }
    g_insTable = bare;
    g_insFormText = s;
}

static void commitInsertForm()
{
    std::vector<std::string> colNames, vals;
    size_t pos = 0;
    while (pos <= g_insFormResult.size()) {
        size_t nl = g_insFormResult.find('\n', pos);
        std::string line = g_insFormResult.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? g_insFormResult.size() + 1 : nl + 1;
        line = trimStr(line);
        if (line.empty() || (line.size() >= 2 && line[0] == '-' && line[1] == '-')) continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string col = trimStr(line.substr(0, eq));
        std::string val = trimStr(line.substr(eq + 1));
        if (col.empty() || val.empty()) continue;        // blank value -> default/NULL
        colNames.push_back(col);
        vals.push_back(upperStr(val) == "NULL" ? std::string("NULL") : sqlLiteral(val));
    }
    if (colNames.empty()) { setStatus("Expert insert: nothing to insert (all values blank)."); return; }
    std::string sql = "INSERT INTO " + g_insTable + " (";
    for (size_t i = 0; i < colNames.size(); ++i) { if (i) sql += ", "; sql += colNames[i]; }
    sql += ") VALUES (";
    for (size_t i = 0; i < vals.size(); ++i) { if (i) sql += ", "; sql += vals[i]; }
    sql += ")";
    QueryResult r = deferredExec(sql);
    if (r.ok && r.rowsAffected > 0)
        setStatus(("Inserted 1 row into " + g_insTable + " (uncommitted - F6 to commit).  " + sql).c_str());
    else if (r.ok)
        setStatus("Expert insert: 0 rows affected.");
    else
        setStatus(("Expert insert failed: " + r.message).c_str());
}

static INT_PTR CALLBACK InsFormProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    if (msg == WM_INITDIALOG) {
        SetDlgItemTextA(dlg, IDC_INSFORM_EDIT, g_insFormText.c_str());
        if (g_hMono) SendDlgItemMessageA(dlg, IDC_INSFORM_EDIT, WM_SETFONT, (WPARAM)g_hMono, TRUE);
        return TRUE;
    }
    if (msg == WM_COMMAND) {
        if (LOWORD(wp) == IDOK) {
            HWND e = GetDlgItem(dlg, IDC_INSFORM_EDIT);
            int len = GetWindowTextLengthA(e);
            std::vector<char> buf(len + 1, '\0');
            GetWindowTextA(e, buf.data(), len + 1);
            g_insFormResult.assign(buf.data());
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
    }
    return FALSE;
}

static void doExpertInsert(HWND hwnd, const std::string &tableIn)
{
    if (!g_db.isConnected()) { setStatus("Connect first."); return; }
    std::string table = tableIn.empty() ? selectedObjectName() : tableIn;
    if (table.empty()) { setStatus("Select a table first (in the tree or a single-table result)."); return; }
    buildInsertForm(table);
    if (g_insFormText.empty()) return;             // buildInsertForm reported why
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE);
    if (DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_INSFORM), hwnd, InsFormProc) == IDOK)
        commitInsertForm();
}

// Append a blank, in-memory new row for the user to fill in (one at a time).
static void doInsertRow()
{
    if (g_prefs.expertMode) {                       // Expert mode -> key/sequence-aware form
        doExpertInsert(g_hMain, currentSingleTable());
        return;
    }
    if (!g_prefs.cellEdit) { setStatus("Enable 'Allow editing cell values' in Preferences to insert rows."); return; }
    if (currentIsView()) { setStatus("Insert works on base tables only, not on views."); return; }
    if (currentSingleTable().empty() || !gridHasRowids()) {
        setStatus("Insert needs a simple single-table query."); return;
    }
    if (g_newRowActive) { setStatus("Finish the current new row first (Save new row or Delete row)."); return; }
    int nc = (int)g_lastResult.columns.size();
    if (nc <= 0) return;
    if (g_lastResult.rowids.size() < g_lastResult.rows.size())
        g_lastResult.rowids.resize(g_lastResult.rows.size(), "");
    g_lastResult.rows.push_back(std::vector<std::string>(nc, ""));
    g_lastResult.rowids.push_back("");                 // no ROWID until inserted
    int idx = (int)g_lastResult.rows.size() - 1;
    g_newRowActive = true; g_newRowIndex = idx;

    LVITEMA it; ZeroMemory(&it, sizeof(it));
    it.mask = LVIF_TEXT; it.iItem = idx; it.pszText = (LPSTR)"";
    int li = ListView_InsertItem(g_hList, &it);
    for (int c = 0; c < nc; ++c) ListView_SetItemText(g_hList, li, c + 1, (LPSTR)"");
    for (int c = 0; c < nc; ++c) g_dirtyCells.insert((long long)idx * 100000 + c);
    ListView_EnsureVisible(g_hList, li, FALSE);
    ListView_SetItemState(g_hList, li, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    InvalidateRect(g_hList, nullptr, FALSE);
    setStatus("New row added - double-click cells to fill, then right-click > Save new row.");
}

// Build and run an INSERT from the staged new row (deferred), then refresh.
static void doSaveNewRow()
{
    if (!g_newRowActive) { setStatus("No new row to save - use Insert row first."); return; }
    if (currentIsView()) { setStatus("Insert works on base tables only, not on views."); return; }
    std::string table = currentSingleTable();
    if (table.empty()) { setStatus("Save needs a simple single-table query."); return; }
    int idx = g_newRowIndex;
    if (idx < 0 || idx >= (int)g_lastResult.rows.size()) { g_newRowActive = false; return; }
    const std::vector<std::string> &row = g_lastResult.rows[idx];
    std::string cols, vals; int nset = 0;
    for (size_t c = 0; c < g_lastResult.columns.size() && c < row.size(); ++c) {
        if (row[c].empty()) continue;                  // blank -> column default / NULL
        if (nset++) { cols += ", "; vals += ", "; }
        cols += g_lastResult.columns[c];
        vals += sqlLiteral(row[c]);
    }
    if (nset == 0) { setStatus("Fill at least one cell before saving the new row."); return; }
    std::string sql = "INSERT INTO " + table + " (" + cols + ") VALUES (" + vals + ")";
    QueryResult r = deferredExec(sql);
    if (r.ok && r.rowsAffected > 0) {
        g_newRowActive = false; g_newRowIndex = -1;
        setStatus(("Inserted 1 row (uncommitted - F6 to commit).  " + sql).c_str());
        refreshLastResult();                           // re-fetch: new row shows with its ROWID
    } else if (r.ok) {
        setStatus("Insert affected 0 rows.");
    } else {
        setStatus(("Insert failed: " + r.message).c_str());
    }
}

// Delete the selected row: an unsaved new row is just dropped; an existing row
// is deleted by ROWID (deferred) and the grid is refreshed.
static void doDeleteRow()
{
    if (!g_prefs.cellEdit) { setStatus("Enable 'Allow editing cell values' in Preferences to delete rows."); return; }
    int sel = ListView_GetNextItem(g_hList, -1, LVNI_SELECTED);
    if (sel < 0) { setStatus("Select a row to delete."); return; }

    if (g_newRowActive && sel == g_newRowIndex) {      // discard the unsaved new row
        ListView_DeleteItem(g_hList, sel);
        if (!g_lastResult.rows.empty())   g_lastResult.rows.pop_back();
        if (!g_lastResult.rowids.empty()) g_lastResult.rowids.pop_back();
        for (auto i = g_dirtyCells.begin(); i != g_dirtyCells.end(); )
            if ((int)(*i / 100000) == sel) i = g_dirtyCells.erase(i); else ++i;
        g_newRowActive = false; g_newRowIndex = -1;
        InvalidateRect(g_hList, nullptr, TRUE);
        setStatus("New row discarded.");
        return;
    }
    if (g_newRowActive) { setStatus("Finish the new row first (Save new row or select it to discard)."); return; }

    if (currentIsView()) { setStatus("Delete works on base tables only, not on views."); return; }
    std::string table = currentSingleTable();
    std::string rowid = (sel < (int)g_lastResult.rowids.size()) ? g_lastResult.rowids[sel] : "";
    if (table.empty() || rowid.empty()) { setStatus("Delete needs a simple single-table query with ROWID."); return; }
    if (MessageBoxA(g_hMain,
            ("Delete this row from " + table + "?\n\n"
             "The change stays uncommitted until you press F6 (Commit).").c_str(),
            "Delete row", MB_OKCANCEL | MB_ICONWARNING) != IDOK) return;

    std::string sql = "DELETE FROM " + table + " WHERE ROWID = '" + rowid + "'";
    QueryResult r = deferredExec(sql);
    if (r.ok && r.rowsAffected > 0) {
        setStatus(("Deleted 1 row (uncommitted - F6 to commit).  " + sql).c_str());
        refreshLastResult();                           // rebuild grid without the row
    } else if (r.ok) {
        setStatus("0 rows deleted - the row could not be matched.");
    } else {
        setStatus(("Delete failed: " + r.message).c_str());
    }
}

// ---- Step 1: grid usability (sort / copy / count) ------------------------
static int  g_sortCol = -1;
static bool g_sortAsc = true;

static void copyTextToClipboard(const std::string &text)
{
    if (!OpenClipboard(g_hMain)) return;
    EmptyClipboard();
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, text.size() + 1);
    if (h) {
        void *p = GlobalLock(h);
        if (p) { memcpy(p, text.c_str(), text.size() + 1); GlobalUnlock(h); SetClipboardData(CF_TEXT, h); }
    }
    CloseClipboard();
}
static std::vector<int> selectedGridRows()
{
    std::vector<int> v; int i = -1;
    while ((i = ListView_GetNextItem(g_hList, i, LVNI_SELECTED)) >= 0) v.push_back(i);
    return v;
}
// Click a column header to sort the in-memory result by that column (toggles asc/desc).
// Reliable column reorder via the list-view column-order array (independent of
// native header drag, which is environment-flaky). dir = -1 left, +1 right.
// The hidden column 0 is kept at visual position 0.
static void moveGridColumn(int dataCol, int dir)
{
    HWND hdr = ListView_GetHeader(g_hList);
    int total = Header_GetItemCount(hdr);
    if (total <= 2 || dataCol < 0) return;
    std::vector<int> order(total);
    if (!ListView_GetColumnOrderArray(g_hList, total, order.data())) return;
    int lvCol = dataCol + 1;                       // +1: skip hidden col 0
    int pos = -1;
    for (int i = 0; i < total; ++i) if (order[i] == lvCol) { pos = i; break; }
    if (pos < 0) return;
    int npos = pos + dir;
    if (npos < 1 || npos >= total) return;         // never pass the hidden col 0
    std::swap(order[pos], order[npos]);
    ListView_SetColumnOrderArray(g_hList, total, order.data());
    InvalidateRect(g_hList, nullptr, TRUE);
}

// Move the column with ListView index `srcLv` to the visual slot currently held
// by `dstLv` (used by the header drag-and-drop). Works purely on the column
// order array, the same mechanism the right-click "Move" uses, so it is
// reliable regardless of theme. The hidden column 0 always stays at slot 0.
static void moveColumnTo(int srcLv, int dstLv)
{
    if (srcLv == dstLv || srcLv < 1 || dstLv < 1) return;
    HWND hdr = ListView_GetHeader(g_hList);
    int total = Header_GetItemCount(hdr);
    if (total <= 2) return;
    std::vector<int> order(total);
    if (!ListView_GetColumnOrderArray(g_hList, total, order.data())) return;
    int sp = -1, dp = -1;
    for (int i = 0; i < total; ++i) { if (order[i] == srcLv) sp = i; if (order[i] == dstLv) dp = i; }
    if (sp < 1 || dp < 1) return;                     // never disturb hidden col 0
    int v = order[sp];
    order.erase(order.begin() + sp);
    int ndp = -1;
    for (int i = 0; i < (int)order.size(); ++i) if (order[i] == dstLv) { ndp = i; break; }
    if (ndp < 0) return;
    int insertAt = (sp < dp) ? ndp + 1 : ndp;          // drop after when moving right, before when moving left
    if (insertAt < 1) insertAt = 1;
    if (insertAt > (int)order.size()) insertAt = (int)order.size();
    order.insert(order.begin() + insertAt, v);
    ListView_SetColumnOrderArray(g_hList, total, order.data());
    InvalidateRect(g_hList, nullptr, TRUE);
}

static void sortGridByColumn(int dataCol)
{
    int nc = (int)g_lastResult.columns.size();
    if (dataCol < 0 || dataCol >= nc || g_lastResult.rows.empty()) return;
    if (g_sortCol == dataCol) g_sortAsc = !g_sortAsc; else { g_sortCol = dataCol; g_sortAsc = true; }

    bool numeric = true;
    for (auto &r : g_lastResult.rows)
        if (dataCol < (int)r.size() && !r[dataCol].empty() && !looksNumeric(r[dataCol])) { numeric = false; break; }

    std::vector<int> idx(g_lastResult.rows.size());
    for (size_t i = 0; i < idx.size(); ++i) idx[i] = (int)i;
    std::stable_sort(idx.begin(), idx.end(), [&](int a, int b) {
        const std::string &va = dataCol < (int)g_lastResult.rows[a].size() ? g_lastResult.rows[a][dataCol] : std::string();
        const std::string &vb = dataCol < (int)g_lastResult.rows[b].size() ? g_lastResult.rows[b][dataCol] : std::string();
        int cmp;
        if (numeric) { double da = atof(va.c_str()), db = atof(vb.c_str()); cmp = (da < db) ? -1 : (da > db) ? 1 : 0; }
        else cmp = va.compare(vb);
        return g_sortAsc ? (cmp < 0) : (cmp > 0);
    });
    std::vector<std::vector<std::string>> rows; rows.reserve(idx.size());
    bool haveRids = !g_lastResult.rowids.empty();
    std::vector<std::string> rids;
    for (int i : idx) {
        rows.push_back(g_lastResult.rows[i]);
        if (haveRids) rids.push_back(i < (int)g_lastResult.rowids.size() ? g_lastResult.rowids[i] : "");
    }
    g_lastResult.rows = std::move(rows);
    if (haveRids) g_lastResult.rowids = std::move(rids);
    g_newRowActive = false; g_newRowIndex = -1;          // row order changed
    if (g_activeTab >= 0 && g_activeTab < (int)g_tabs.size())
        g_tabs[g_activeTab]->lastResult = g_lastResult;
    showResult(g_lastResult);
    // Native up/down arrow on the sorted column header (cleared on the others).
    HWND hHdr = ListView_GetHeader(g_hList);
    if (hHdr) {
        int hc = (int)SendMessageA(hHdr, HDM_GETITEMCOUNT, 0, 0);
        for (int c = 0; c < hc; ++c) {
            HDITEMA hi; ZeroMemory(&hi, sizeof(hi)); hi.mask = HDI_FORMAT;
            SendMessageA(hHdr, HDM_GETITEMA, c, (LPARAM)&hi);
            hi.fmt &= ~(HDF_SORTUP | HDF_SORTDOWN);
            if (c == dataCol + 1) hi.fmt |= (g_sortAsc ? HDF_SORTUP : HDF_SORTDOWN);
            SendMessageA(hHdr, HDM_SETITEMA, c, (LPARAM)&hi);
        }
    }
    setStatus((std::string("Sorted by ") + g_lastResult.columns[dataCol] +
               (g_sortAsc ? " (ascending)" : " (descending)")).c_str());
}

// When several result rows are selected, show a live Count / Sum / Avg / Min / Max of
// the active sort column (spreadsheet-style) in the message pane. With 0-1 rows
// selected, restore the last normal message. g_lastResult's row order matches the
// grid (sorting reorders both together), so item index == row index.
static void updateSelectionAggregate()
{
    if (!g_hList || !g_hStatus) return;
    int sel   = ListView_GetSelectedCount(g_hList);
    int total = (int)g_lastResult.rows.size();
    int foc   = ListView_GetNextItem(g_hList, -1, LVNI_FOCUSED);

    // Pane 2: current row number / selection count / total rows.
    {
        char rb[96];
        if (sel > 1)                     wsprintfA(rb, "%d of %d selected", sel, total);
        else if (foc >= 0)               wsprintfA(rb, "row %d of %d", foc + 1, total);
        else if (g_lastResult.truncated) wsprintfA(rb, "%d rows (capped)", total);
        else                             wsprintfA(rb, "%d rows", total);
        SendMessageA(g_hStatus, SB_SETTEXTA, 2, (LPARAM)rb);
    }

    if (sel <= 1) {
        SendMessageA(g_hStatus, SB_SETTEXTA, 0, (LPARAM)g_statusBase.c_str());
        return;
    }
    auto dtos = [](double d) -> std::string {
        char b[64]; snprintf(b, sizeof(b), "%.2f", d);
        std::string s(b);
        if (s.size() > 3 && s.compare(s.size() - 3, 3, ".00") == 0) s.erase(s.size() - 3);
        return formatNumber(s);
    };
    int col = g_sortCol;
    bool haveNum = false; double sum = 0, mn = 0, mx = 0; int cnt = 0;
    if (col >= 0 && col < (int)g_lastResult.columns.size()) {
        int i = -1;
        while ((i = ListView_GetNextItem(g_hList, i, LVNI_SELECTED)) != -1) {
            if (i < 0 || i >= total || col >= (int)g_lastResult.rows[i].size()) continue;
            const std::string &v = g_lastResult.rows[i][col];
            if (v.empty() || !looksNumeric(v)) continue;
            double d = atof(v.c_str());
            if (!haveNum) { mn = mx = d; haveNum = true; } else { if (d < mn) mn = d; if (d > mx) mx = d; }
            sum += d; ++cnt;
        }
    }
    std::string msg = std::to_string(sel) + " selected";
    if (cnt > 0)
        msg += "  |  " + g_lastResult.columns[col] + ":  sum " + dtos(sum) +
               "   avg " + dtos(sum / cnt) + "   min " + dtos(mn) + "   max " + dtos(mx);
    SendMessageA(g_hStatus, SB_SETTEXTA, 0, (LPARAM)msg.c_str());
}
static void copyGridCsv()
{
    if (g_lastResult.columns.empty()) { setStatus("No result to copy."); return; }
    std::vector<int> sel = selectedGridRows();
    std::string out;
    for (size_t c = 0; c < g_lastResult.columns.size(); ++c) { if (c) out += ","; out += csvField(g_lastResult.columns[c]); }
    out += "\r\n";
    auto emit = [&](int ri) {
        const auto &row = g_lastResult.rows[ri];
        for (size_t c = 0; c < g_lastResult.columns.size(); ++c) { if (c) out += ","; out += csvField(c < row.size() ? row[c] : ""); }
        out += "\r\n";
    };
    if (sel.empty()) for (int i = 0; i < (int)g_lastResult.rows.size(); ++i) emit(i);
    else             for (int i : sel) emit(i);
    copyTextToClipboard(out);
    setStatus(("Copied " + std::to_string(sel.empty() ? g_lastResult.rows.size() : sel.size()) + " row(s) as CSV.").c_str());
}
static void copyGridInsert()
{
    if (g_lastResult.columns.empty()) { setStatus("No result to copy."); return; }
    std::string table = currentSingleTable(); if (table.empty()) table = "TABLE_NAME";
    std::vector<int> sel = selectedGridRows();
    std::string cols;
    for (size_t c = 0; c < g_lastResult.columns.size(); ++c) { if (c) cols += ", "; cols += g_lastResult.columns[c]; }
    std::string out;
    auto emit = [&](int ri) {
        const auto &row = g_lastResult.rows[ri];
        std::string vals;
        for (size_t c = 0; c < g_lastResult.columns.size(); ++c) { if (c) vals += ", "; vals += sqlLiteral(c < row.size() ? row[c] : ""); }
        out += "INSERT INTO " + table + " (" + cols + ") VALUES (" + vals + ");\r\n";
    };
    if (sel.empty()) for (int i = 0; i < (int)g_lastResult.rows.size(); ++i) emit(i);
    else             for (int i : sel) emit(i);
    copyTextToClipboard(out);
    setStatus(("Copied " + std::to_string(sel.empty() ? g_lastResult.rows.size() : sel.size()) + " row(s) as INSERT.").c_str());
}
static void copyGridCell()
{
    if (g_ctxRow < 0 || g_ctxRow >= (int)g_lastResult.rows.size() || g_ctxCol < 0) { setStatus("Right-click a cell first."); return; }
    const auto &row = g_lastResult.rows[g_ctxRow];
    copyTextToClipboard(g_ctxCol < (int)row.size() ? row[g_ctxCol] : "");
    setStatus("Cell copied.");
}
static void countGridRows()
{
    size_t total = g_lastResult.rows.size();
    size_t sel   = selectedGridRows().size();

    std::string box = "Rows in result:  " + std::to_string(total);
    if (g_lastResult.truncated)
        box += "\n(result was capped by the row limit - more rows exist; "
               "raise Max rows in Preferences, or run COUNT(*), for the true total)";
    if (sel > 0)
        box += "\n\nSelected rows:   " + std::to_string(sel);

    setStatus(("Rows: " + std::to_string(total) +
               "   Selected: " + std::to_string(sel)).c_str());
    MessageBoxA(g_hMain, box.c_str(), "Count rows", MB_OK | MB_ICONINFORMATION);
}

// ---- CSV import -----------------------------------------------------------
// Parse CSV text into rows of fields. Handles "quoted" fields, doubled quotes
// ("" -> "), commas, CR/LF, and newlines inside quotes.
static std::vector<std::vector<std::string>> parseCsv(const std::string &data, char delim = ',')
{
    std::vector<std::vector<std::string>> rows;
    std::vector<std::string> cur;
    std::string field;
    bool inQ = false;
    auto endField = [&]() { cur.push_back(field); field.clear(); };
    auto endRow   = [&]() { endField(); rows.push_back(cur); cur.clear(); };
    for (size_t i = 0, n = data.size(); i < n; ++i) {
        char c = data[i];
        if (inQ) {
            if (c == '"') {
                if (i + 1 < n && data[i + 1] == '"') { field += '"'; ++i; }
                else inQ = false;
            } else field += c;
        } else if (c == '"') {
            inQ = true;
        } else if (c == delim) {
            endField();
        } else if (c == '\r') {
            // ignore; '\n' ends the row
        } else if (c == '\n') {
            endRow();
        } else {
            field += c;
        }
    }
    if (!field.empty() || !cur.empty()) endRow();      // trailing row w/o newline
    if (!rows.empty()) {                               // drop a blank trailing row
        auto &last = rows.back();
        if (last.size() == 1 && last[0].empty()) rows.pop_back();
    }
    return rows;
}

// Guess the delimiter from the first line: whichever of , \t ; | occurs most.
static char detectDelim(const std::string &data)
{
    std::string first; bool q = false;
    for (char c : data) {
        if (c == '"') q = !q;
        if (c == '\n' && !q) break;
        if (c != '\r') first += c;
    }
    const char cands[] = { ',', '\t', ';', '|' };
    char best = ','; int bestN = -1;
    for (char d : cands) {
        int n = 0; bool inq = false;
        for (char c : first) { if (c == '"') inq = !inq; else if (c == d && !inq) ++n; }
        if (n > bestN) { bestN = n; best = d; }
    }
    return best;
}

// Make a legal Oracle column name from a header (for create-from-file).
static std::string sanitizeColName(const std::string &h, int ordinal)
{
    std::string o;
    for (char c : h) o += (isalnum((unsigned char)c) || c == '_') ? (char)toupper((unsigned char)c) : '_';
    while (o.size() > 1 && o.back() == '_') o.pop_back();
    size_t s = o.find_first_not_of('_');
    if (s != std::string::npos) o = o.substr(s);
    if (o.empty() || !isalpha((unsigned char)o[0])) o = "C" + o;
    if (o.size() > 30) o = o.substr(0, 30);
    if (o.empty()) o = "COL" + std::to_string(ordinal + 1);
    return o;
}

// ======================= Binary .xlsx import ===============================
// A .xlsx is a ZIP of XML parts; the parts are usually DEFLATE-compressed, so
// we include a small raw-inflate (RFC 1951) decoder. This block was developed
// and verified against real spreadsheet/openpyxl files before being added here.
struct XzBitReader {
    const unsigned char* p; size_t n; size_t pos = 0; int bitbuf = 0; int bitcnt = 0;
    XzBitReader(const std::string& s) : p((const unsigned char*)s.data()), n(s.size()) {}
    int getbit() { if (bitcnt == 0) { if (pos >= n) return -1; bitbuf = p[pos++]; bitcnt = 8; }
                   int b = bitbuf & 1; bitbuf >>= 1; bitcnt--; return b; }
    int getbits(int c) { int v = 0; for (int i = 0; i < c; i++) { int b = getbit(); if (b < 0) return -1; v |= b << i; } return v; }
    void align() { bitcnt = 0; }
};
struct XzHuff { std::vector<short> count, symbol; };
static void xzConstruct(XzHuff& h, const std::vector<short>& lengths) {
    int n = (int)lengths.size();
    h.count.assign(16, 0); h.symbol.assign(n, 0);
    for (int i = 0; i < n; i++) h.count[lengths[i]]++;
    h.count[0] = 0;
    std::vector<short> offs(16, 0);
    for (int len = 1; len < 16; len++) offs[len] = offs[len - 1] + h.count[len - 1];
    for (int sym = 0; sym < n; sym++) if (lengths[sym]) h.symbol[offs[lengths[sym]]++] = (short)sym;
}
static int xzDecode(XzBitReader& br, const XzHuff& h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len < 16; len++) {
        int b = br.getbit(); if (b < 0) return -1;
        code |= b;
        int cnt = h.count[len];
        if (code - cnt < first) return h.symbol[index + (code - first)];
        index += cnt; first += cnt; first <<= 1; code <<= 1;
    }
    return -1;
}
static const int XZ_LBASE[] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
static const int XZ_LEXT[]  = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
static const int XZ_DBASE[] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
static const int XZ_DEXT[]  = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
static bool xzInflateBlock(XzBitReader& br, std::string& out, const XzHuff& lh, const XzHuff& dh) {
    for (;;) {
        int sym = xzDecode(br, lh); if (sym < 0) return false;
        if (sym == 256) return true;
        if (sym < 256) { out += (char)sym; continue; }
        sym -= 257; if (sym >= 29) return false;
        int len = XZ_LBASE[sym] + br.getbits(XZ_LEXT[sym]);
        int ds = xzDecode(br, dh); if (ds < 0 || ds >= 30) return false;
        int dist = XZ_DBASE[ds] + br.getbits(XZ_DEXT[ds]);
        if ((size_t)dist > out.size()) return false;
        size_t start = out.size() - dist;
        for (int i = 0; i < len; i++) out += out[start + i];
    }
}
static bool xzInflate(const std::string& in, std::string& out) {
    XzBitReader br(in);
    XzHuff fixedL, fixedD;
    { std::vector<short> ll(288);
      for (int i = 0; i < 144; i++) ll[i] = 8; for (int i = 144; i < 256; i++) ll[i] = 9;
      for (int i = 256; i < 280; i++) ll[i] = 7; for (int i = 280; i < 288; i++) ll[i] = 8;
      xzConstruct(fixedL, ll);
      std::vector<short> dl(30, 5); xzConstruct(fixedD, dl); }
    for (;;) {
        int bfinal = br.getbit(); if (bfinal < 0) return false;
        int btype = br.getbits(2); if (btype < 0) return false;
        if (btype == 0) {
            br.align();
            if (br.pos + 4 > br.n) return false;
            int len = br.p[br.pos] | (br.p[br.pos + 1] << 8); br.pos += 4;
            if (br.pos + len > br.n) return false;
            out.append((const char*)br.p + br.pos, len); br.pos += len;
        } else if (btype == 1) {
            if (!xzInflateBlock(br, out, fixedL, fixedD)) return false;
        } else if (btype == 2) {
            int hlit = br.getbits(5) + 257, hdist = br.getbits(5) + 1, hclen = br.getbits(4) + 4;
            static const int ord[] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
            std::vector<short> cl(19, 0);
            for (int i = 0; i < hclen; i++) cl[ord[i]] = (short)br.getbits(3);
            XzHuff clh; xzConstruct(clh, cl);
            std::vector<short> lens; lens.reserve(hlit + hdist);
            while ((int)lens.size() < hlit + hdist) {
                int s = xzDecode(br, clh); if (s < 0) return false;
                if (s < 16) lens.push_back((short)s);
                else if (s == 16) { if (lens.empty()) return false; int r = br.getbits(2) + 3; short v = lens.back(); while (r--) lens.push_back(v); }
                else if (s == 17) { int r = br.getbits(3) + 3; while (r--) lens.push_back(0); }
                else { int r = br.getbits(7) + 11; while (r--) lens.push_back(0); }
            }
            std::vector<short> ll(lens.begin(), lens.begin() + hlit), dl(lens.begin() + hlit, lens.end());
            XzHuff lh, dh; xzConstruct(lh, ll); xzConstruct(dh, dl);
            if (!xzInflateBlock(br, out, lh, dh)) return false;
        } else return false;
        if (bfinal) break;
    }
    return true;
}
static unsigned zipRd32(const unsigned char* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((unsigned)p[3] << 24); }
static unsigned short zipRd16(const unsigned char* p) { return (unsigned short)(p[0] | (p[1] << 8)); }
static bool zipRead(const std::string& zip, const std::string& want, std::string& out) {
    const unsigned char* d = (const unsigned char*)zip.data(); size_t n = zip.size();
    if (n < 22) return false;
    size_t eocd = 0; bool found = false;
    for (size_t i = n - 22 + 1; i-- > 0;) { if (zipRd32(d + i) == 0x06054b50) { eocd = i; found = true; break; } if (n - i > 65557) break; }
    if (!found) return false;
    unsigned short cnt = zipRd16(d + eocd + 10); unsigned cdoff = zipRd32(d + eocd + 16);
    size_t p = cdoff;
    for (int e = 0; e < cnt && p + 46 <= n; e++) {
        if (zipRd32(d + p) != 0x02014b50) return false;
        unsigned short method = zipRd16(d + p + 10);
        unsigned csize = zipRd32(d + p + 20), usize = zipRd32(d + p + 24);
        unsigned short fnl = zipRd16(d + p + 28), efl = zipRd16(d + p + 30), cml = zipRd16(d + p + 32);
        unsigned lho = zipRd32(d + p + 42);
        std::string name((const char*)d + p + 46, fnl);
        if (name == want) {
            if (lho + 30 > n) return false;
            unsigned short lfnl = zipRd16(d + lho + 26), lefl = zipRd16(d + lho + 28);
            size_t data = lho + 30 + lfnl + lefl;
            if (data + csize > n) return false;
            std::string comp((const char*)d + data, csize);
            if (method == 0) { out = comp; return true; }
            if (method == 8) { out.clear(); out.reserve(usize); return xzInflate(comp, out); }
            return false;
        }
        p += 46 + fnl + efl + cml;
    }
    return false;
}
static std::string xlsxUnesc(const std::string& s) {
    std::string o; o.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (s[i] == '&') {
            if (!s.compare(i, 5, "&amp;"))  { o += '&';  i += 5; continue; }
            if (!s.compare(i, 4, "&lt;"))   { o += '<';  i += 4; continue; }
            if (!s.compare(i, 4, "&gt;"))   { o += '>';  i += 4; continue; }
            if (!s.compare(i, 6, "&quot;")) { o += '"';  i += 6; continue; }
            if (!s.compare(i, 6, "&apos;")) { o += '\''; i += 6; continue; }
            if (!s.compare(i, 5, "&#10;"))  { o += '\n'; i += 5; continue; }
            if (!s.compare(i, 5, "&#13;"))  { o += '\r'; i += 5; continue; }
        }
        o += s[i++];
    }
    return o;
}
static int xlsxColFromRef(const std::string& ref) {
    int c = 0; for (char ch : ref) { if (ch >= 'A' && ch <= 'Z') c = c * 26 + (ch - 'A' + 1); else break; } return c - 1;
}
static std::string xlsxAttr(const std::string& tag, const std::string& name) {
    size_t k = tag.find(name + "=\""); if (k == std::string::npos) return "";
    k += name.size() + 2; size_t e = tag.find('"', k); if (e == std::string::npos) return "";
    return tag.substr(k, e - k);
}
static std::string xlsxBetween(const std::string& s, const std::string& open, const std::string& close) {
    size_t a = s.find(open); if (a == std::string::npos) return "";
    a = s.find('>', a); if (a == std::string::npos) return ""; a++;
    size_t b = s.find(close, a); if (b == std::string::npos) return "";
    return s.substr(a, b - a);
}
static std::vector<std::string> xlsxSharedStrings(const std::string& xml) {
    std::vector<std::string> out; size_t i = 0;
    for (;;) {
        size_t si = xml.find("<si", i); if (si == std::string::npos) break;
        size_t se = xml.find("</si>", si); if (se == std::string::npos) break;
        std::string blk = xml.substr(si, se - si);
        std::string val; size_t t = 0;
        for (;;) {
            size_t to = blk.find("<t", t); if (to == std::string::npos) break;
            size_t tg = blk.find('>', to); if (tg == std::string::npos) break;
            if (blk[tg - 1] == '/') { t = tg + 1; continue; }
            size_t tc = blk.find("</t>", tg); if (tc == std::string::npos) break;
            val += blk.substr(tg + 1, tc - (tg + 1)); t = tc + 4;
        }
        out.push_back(xlsxUnesc(val)); i = se + 5;
    }
    return out;
}
static std::vector<std::vector<std::string>> xlsxParseSheet(const std::string& xml, const std::vector<std::string>& shared) {
    std::map<int, std::map<int, std::string>> grid; int maxRow = -1, maxCol = -1;
    size_t i = 0;
    for (;;) {
        size_t ro = xml.find("<row", i); if (ro == std::string::npos) break;
        size_t rc = xml.find("</row>", ro);
        size_t rgt = xml.find('>', ro);
        bool selfClosed = (rgt != std::string::npos && xml[rgt - 1] == '/');
        size_t rowEnd = selfClosed ? rgt : (rc == std::string::npos ? xml.size() : rc);
        std::string rowTag = xml.substr(ro, rgt - ro + 1);
        int rnum = atoi(xlsxAttr(rowTag, "r").c_str()); if (rnum <= 0) rnum = maxRow + 2;
        int ri = rnum - 1; if (ri > maxRow) maxRow = ri;
        if (!selfClosed) {
            std::string body = xml.substr(rgt + 1, rowEnd - (rgt + 1));
            size_t c = 0;
            for (;;) {
                size_t co = body.find("<c", c); if (co == std::string::npos) break;
                size_t cgt = body.find('>', co); if (cgt == std::string::npos) break;
                bool cself = (body[cgt - 1] == '/');
                std::string cellTag = body.substr(co, cgt - co + 1);
                std::string ref = xlsxAttr(cellTag, "r"), ty = xlsxAttr(cellTag, "t");
                int ci = ref.empty() ? -1 : xlsxColFromRef(ref);
                std::string val;
                if (!cself) {
                    size_t cc = body.find("</c>", cgt);
                    std::string cell = body.substr(cgt + 1, (cc == std::string::npos ? body.size() : cc) - (cgt + 1));
                    if (ty == "inlineStr") val = xlsxUnesc(xlsxBetween(cell, "<t", "</t>"));
                    else {
                        std::string v = xlsxUnesc(xlsxBetween(cell, "<v", "</v>"));
                        if (ty == "s") { int idx = atoi(v.c_str()); val = (idx >= 0 && idx < (int)shared.size()) ? shared[idx] : ""; }
                        else val = v;
                    }
                    c = (cc == std::string::npos ? body.size() : cc + 4);
                } else c = cgt + 1;
                if (ci < 0) ci = maxCol + 1;
                if (ci > maxCol) maxCol = ci;
                grid[ri][ci] = val;
            }
        }
        i = selfClosed ? rgt + 1 : (rc == std::string::npos ? xml.size() : rc + 6);
    }
    std::vector<std::vector<std::string>> rows;
    for (int r = 0; r <= maxRow; r++) {
        std::vector<std::string> row(maxCol + 1, "");
        auto it = grid.find(r);
        if (it != grid.end()) for (auto& kv : it->second) if (kv.first <= maxCol) row[kv.first] = kv.second;
        rows.push_back(row);
    }
    while (!rows.empty()) { bool empty = true; for (auto& c : rows.back()) if (!c.empty()) { empty = false; break; } if (empty) rows.pop_back(); else break; }
    return rows;
}
// Parse the first worksheet of an in-memory .xlsx into rows of strings.
static bool xlsxParse(const std::string& data, std::vector<std::vector<std::string>>& rows) {
    std::string sheet, ss;
    if (!zipRead(data, "xl/worksheets/sheet1.xml", sheet)) return false;
    std::vector<std::string> shared;
    if (zipRead(data, "xl/sharedStrings.xml", ss)) shared = xlsxSharedStrings(ss);
    rows = xlsxParseSheet(sheet, shared);
    return true;
}

// Import a CSV file into an existing table, mapping columns by header name.
// ---- multi-sheet .xlsx helpers -------------------------------------------
// List the workbook's sheets (display name + zip path), in tab order. Names come
// from xl/workbook.xml; the relationship ids there are resolved to worksheet parts
// via xl/_rels/workbook.xml.rels. Falls back to sheetN.xml by position.
static bool xlsxSheetNames(const std::string& data,
                           std::vector<std::string>& names,
                           std::vector<std::string>& paths) {
    std::string wb, rels;
    if (!zipRead(data, "xl/workbook.xml", wb)) return false;
    zipRead(data, "xl/_rels/workbook.xml.rels", rels);
    auto attrOf = [](const std::string& tag, const char* a) -> std::string {
        std::string k = std::string(a) + "=\"";
        size_t s = tag.find(k); if (s == std::string::npos) return std::string();
        s += k.size(); size_t q = tag.find('"', s);
        return q == std::string::npos ? std::string() : tag.substr(s, q - s);
    };
    std::map<std::string, std::string> rid2tgt;
    for (size_t p = 0; (p = rels.find("<Relationship", p)) != std::string::npos; ) {
        size_t e = rels.find('>', p); if (e == std::string::npos) break;
        std::string tag = rels.substr(p, e - p);
        std::string id = attrOf(tag, "Id"), tgt = attrOf(tag, "Target");
        if (!id.empty() && !tgt.empty()) rid2tgt[id] = tgt;
        p = e + 1;
    }
    for (size_t p = 0; (p = wb.find("<sheet ", p)) != std::string::npos; ) {
        size_t e = wb.find('>', p); if (e == std::string::npos) break;
        std::string tag = wb.substr(p, e - p);
        std::string nm = attrOf(tag, "name");
        std::string rid = attrOf(tag, "r:id"); if (rid.empty()) rid = attrOf(tag, "r:Id");
        std::string tgt = rid2tgt.count(rid) ? rid2tgt[rid] : std::string();
        std::string sp;
        if (!tgt.empty()) {
            if (tgt.rfind("/xl/", 0) == 0)      sp = tgt.substr(1);
            else if (tgt.rfind("xl/", 0) == 0)  sp = tgt;
            else                                sp = "xl/" + tgt;
        }
        names.push_back(xlsxUnesc(nm));
        paths.push_back(sp);
        p = e + 1;
    }
    for (size_t i = 0; i < paths.size(); ++i)
        if (paths[i].empty())
            paths[i] = "xl/worksheets/sheet" + std::to_string(i + 1) + ".xml";
    return !names.empty();
}

// Parse one worksheet (by its zip path) into rows, resolving shared strings.
static bool xlsxParseSheetPath(const std::string& data, const std::string& path,
                               std::vector<std::vector<std::string>>& rows) {
    std::string sheet, ss;
    if (!zipRead(data, path, sheet)) return false;
    std::vector<std::string> shared;
    if (zipRead(data, "xl/sharedStrings.xml", ss)) shared = xlsxSharedStrings(ss);
    rows = xlsxParseSheet(sheet, shared);
    return true;
}

// Find a free table name: base, then base1, base2, ... (optionally within 'schema').
static std::string uniqueTableName(Db& db, const std::string& schema, const std::string& base) {
    auto exists = [&](const std::string& n) -> bool {
        std::string q = schema.empty() ? n : schema + "." + n;
        QueryResult r = db.execute("SELECT * FROM " + q + " WHERE 1=0");
        return r.ok && !r.columns.empty();
    };
    std::string b = base;
    if (b.size() > 26) b = b.substr(0, 26);          // leave room for a numeric suffix
    if (b.empty()) b = "IMPORT";
    if (!exists(b)) return b;
    for (int i = 1; i < 100000; ++i) {
        std::string c = b + std::to_string(i);
        if (!exists(c)) return c;
    }
    return b;
}

// Create a fresh all-VARCHAR2(4000) table (name uniquified) from 'rows' and load
// them. If 'hasHeader', row 0 supplies column names; else COL1..COLn. Appends a
// one-line summary to 'report'. Returns the created table name ("" on failure).
static std::string importRowsAsTable(Db& db, std::vector<std::vector<std::string>> rows,
                                     bool hasHeader, const std::string& schema,
                                     const std::string& baseName, std::string& report,
                                     std::atomic<long long>* progress = nullptr,
                                     std::atomic<bool>* cancel = nullptr) {
    if (rows.empty()) { report += baseName + ": empty - skipped\n"; return std::string(); }
    std::vector<std::string> headers;
    if (hasHeader) { headers = rows[0]; rows.erase(rows.begin()); }
    else {
        size_t ncol = 0; for (auto& r : rows) if (r.size() > ncol) ncol = r.size();
        for (size_t i = 0; i < ncol; ++i) headers.push_back("COL" + std::to_string(i + 1));
    }
    if (rows.empty()) { report += baseName + ": no data rows - skipped\n"; return std::string(); }

    std::string tbl  = uniqueTableName(db, schema, baseName);
    std::string qual = schema.empty() ? tbl : schema + "." + tbl;

    std::vector<std::string> cols, used;
    for (size_t h = 0; h < headers.size(); ++h) {
        std::string cn = sanitizeColName(headers[h], (int)h), base = cn; int dup = 1;
        while (std::find(used.begin(), used.end(), cn) != used.end())
            cn = base.substr(0, 27) + "_" + std::to_string(++dup);
        used.push_back(cn); cols.push_back(cn);
    }
    std::string ddl = "CREATE TABLE " + qual + " (";
    for (size_t i = 0; i < cols.size(); ++i) { if (i) ddl += ", "; ddl += cols[i] + " VARCHAR2(4000)"; }
    ddl += ")";
    QueryResult cr = db.execute(ddl);
    if (!cr.ok) { report += baseName + ": create failed - " + cr.message + "\n"; return std::string(); }

    std::string colList;
    for (size_t i = 0; i < cols.size(); ++i) { if (i) colList += ", "; colList += cols[i]; }
    int okN = 0, failN = 0; std::string firstErr;
    for (auto& row : rows) {
        if (cancel && cancel->load()) break;
        std::string vals;
        for (size_t k = 0; k < cols.size(); ++k) {
            if (k) vals += ", ";
            std::string v = (k < row.size()) ? row[k] : std::string();
            vals += trimStr(v).empty() ? std::string("NULL") : sqlLiteral(v);
        }
        QueryResult ir = db.execute("INSERT INTO " + qual + " (" + colList + ") VALUES (" + vals + ")");
        if (ir.ok) ++okN; else { ++failN; if (firstErr.empty()) firstErr = ir.message; }
        if (progress) progress->fetch_add(1);
    }
    db.commit();
    report += tbl + ": " + std::to_string(okN) + " row(s)";
    if (failN) report += "  (" + std::to_string(failN) + " failed: " + firstErr + ")";
    report += "\n";
    return tbl;
}

// Worker thread for background import: opens its own connection and creates/loads
// each chunk's table there, reporting progress and honoring cancel.
static void bgImportWorker()
{
    Db db;
    if (!db.connect(g_bgConn)) {
        g_bgResultMsg = "Background import: could not open a connection.";
        g_bgRunning.store(false);
        PostMessageA(g_hMain, WM_BGEXPORT_DONE, 0, 0);
        return;
    }
    std::string report; int made = 0;
    for (auto& chunk : g_bgImportChunks) {
        if (g_bgCancel.load()) break;
        std::string base = g_bgImportPrefix.empty() ? sanitizeColName(chunk.first, 0)
                                                     : sanitizeColName(g_bgImportPrefix, 0);
        std::string t = importRowsAsTable(db, chunk.second, g_bgImportHasHeader,
                                          g_bgImportSchema, base, report, &g_bgDone, &g_bgCancel);
        if (!t.empty()) ++made;
    }
    db.disconnect();
    g_bgResultMsg = (g_bgCancel.load() ? "Background import cancelled. " : "Background import finished. ") +
                    ("Created " + std::to_string(made) + " table(s).\n" + report);
    g_bgRunning.store(false);
    PostMessageA(g_hMain, WM_BGEXPORT_DONE, 0, 0);
}

static void bgLaunchImport(HWND hwnd)
{
    g_bgKind = 1;
    g_bgDone.store(0); g_bgCancel.store(false); g_bgResultMsg.clear();
    g_bgTotal = 0;
    for (auto& c : g_bgImportChunks) {
        long long n = (long long)c.second.size() - (g_bgImportHasHeader ? 1 : 0);
        if (n > 0) g_bgTotal += n;
    }
    g_bgRunning.store(true);
    if (g_bgThread.joinable()) g_bgThread.join();
    g_bgThread = std::thread(bgImportWorker);
    SetTimer(hwnd, kBgTimerId, 300, nullptr);
}

// Import a CSV/TXT file or one-or-more sheets of an .xlsx, each into its own new
// all-VARCHAR2 table. Asks: which sheet(s), whether the first row is a header, and
// an optional table-name prefix and schema. Existing names get a numeric suffix.
static void doImportCsv(HWND hwnd)
{
    if (!g_db.isConnected()) {
        MessageBoxA(hwnd, "Connect to a database first.", "Import", MB_ICONINFORMATION);
        return;
    }
    char path[MAX_PATH] = {0};
    OPENFILENAMEA ofn; ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn); ofn.hwndOwner = hwnd;
    ofn.lpstrFilter = "Data files (*.csv;*.txt;*.xlsx)\0*.csv;*.txt;*.xlsx\0"
                      "CSV / text\0*.csv;*.txt\0Spreadsheet\0*.xlsx\0All files\0*.*\0";
    ofn.lpstrFile = path; ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameA(&ofn)) return;

    FILE *f = fopen(path, "rb");
    if (!f) { MessageBoxA(hwnd, "Could not open the file.", "Import", MB_ICONERROR); return; }
    std::string data; char buf[8192]; size_t rd;
    while ((rd = fread(buf, 1, sizeof(buf), f)) > 0) data.append(buf, rd);
    fclose(f);

    // File base name (no path/extension) - used to name CSV tables.
    std::string fileBase;
    { std::string p(path); size_t sl = p.find_last_of("\\/");
      std::string nm = (sl == std::string::npos) ? p : p.substr(sl + 1);
      size_t dot = nm.find_last_of('.'); fileBase = (dot == std::string::npos) ? nm : nm.substr(0, dot); }

    std::string lower; for (char c : std::string(path)) lower += (char)tolower((unsigned char)c);
    bool isXlsx = lower.size() > 5 && lower.compare(lower.size() - 5, 5, ".xlsx") == 0;

    // Gather the chunks to import: each is a (name, rows) pair.
    std::vector<std::pair<std::string, std::vector<std::vector<std::string>>>> chunks;
    if (isXlsx) {
        std::vector<std::string> names, paths;
        if (!xlsxSheetNames(data, names, paths) || names.empty()) {
            std::vector<std::vector<std::string>> rows;                 // fallback: first sheet
            if (!xlsxParse(data, rows)) {
                MessageBoxA(hwnd, "Could not read that .xlsx workbook.", "Import", MB_ICONERROR); return;
            }
            chunks.push_back({ fileBase, rows });
        } else {
            std::vector<int> pick;
            if (names.size() == 1) pick.push_back(0);
            else {
                std::string list;
                for (size_t i = 0; i < names.size(); ++i)
                    list += "  " + std::to_string(i + 1) + ") " + names[i] + "\n";
                std::string q = "This workbook has " + std::to_string(names.size()) + " sheets:\n" +
                                list + "\nImport ALL sheets?\n  Yes = all,  No = choose one.";
                int allq = MessageBoxA(hwnd, q.c_str(), "Import - sheets", MB_YESNOCANCEL | MB_ICONQUESTION);
                if (allq == IDCANCEL) return;
                if (allq == IDYES) { for (size_t i = 0; i < names.size(); ++i) pick.push_back((int)i); }
                else {
                    std::string sel = "1";
                    if (!promptText(hwnd, "Enter the sheet number (1-" + std::to_string(names.size()) + "):", "1", sel)) return;
                    int n = atoi(trimStr(sel).c_str());
                    if (n < 1 || n > (int)names.size()) {
                        MessageBoxA(hwnd, "That sheet number is out of range.", "Import", MB_ICONERROR); return;
                    }
                    pick.push_back(n - 1);
                }
            }
            for (int idx : pick) {
                std::vector<std::vector<std::string>> rows;
                if (xlsxParseSheetPath(data, paths[idx], rows) && !rows.empty())
                    chunks.push_back({ names[idx], rows });
                else
                    chunks.push_back({ names[idx], std::vector<std::vector<std::string>>() });
            }
        }
    } else {
        std::vector<std::vector<std::string>> rows = parseCsv(data, detectDelim(data));
        chunks.push_back({ fileBase, rows });
    }

    bool anyRows = false;
    for (auto& c : chunks) if (!c.second.empty()) { anyRows = true; break; }
    if (!anyRows) { MessageBoxA(hwnd, "Nothing to import (the file/sheets are empty).", "Import", MB_ICONINFORMATION); return; }

    // One header question for the whole import.
    int hdr = MessageBoxA(hwnd,
        "Does the first row contain column names?\n\n"
        "Yes  -  use the first row as column headers.\n"
        "No   -  no header; columns are named COL1, COL2, ...",
        "Import - header row?", MB_YESNOCANCEL | MB_ICONQUESTION);
    if (hdr == IDCANCEL) return;
    bool hasHeader = (hdr == IDYES);

    // Table naming in ONE dialog (schema first, then table name), defaulting to
    // the values set in Preferences.
    std::string schema = g_prefs.importSchema;
    std::string prefix = g_prefs.importPrefix;
    if (!promptImportName(hwnd, schema, prefix)) return;
    schema = trimStr(schema);
    prefix = trimStr(prefix);

    // Guard against very large imports: warn with the row count before starting.
    long long totalRows = 0;
    for (auto& c : chunks) {
        long long n = (long long)c.second.size() - (hasHeader ? 1 : 0);
        if (n > 0) totalRows += n;
    }
    if (totalRows > 100000) {
        std::string q = "This import will insert about " + std::to_string(totalRows) +
                        " row(s) across " + std::to_string(chunks.size()) + " table(s).\n"
                        "That can take a while and create large tables.\n\nContinue?";
        if (MessageBoxA(hwnd, q.c_str(), "Large import", MB_YESNO | MB_ICONWARNING) != IDYES) return;
    }

    // Offer to run the import in the background (if enabled and no job is running).
    if (g_prefs.bgImport && !g_bgRunning.load()) {
        int bgq = MessageBoxA(hwnd,
            "Run this import in the background?\n\n"
            "Yes = keep working while it inserts (cancel via right-click on the grid).\n"
            "No  = import now (the window waits until it finishes).",
            "Import", MB_YESNOCANCEL | MB_ICONQUESTION);
        if (bgq == IDCANCEL) return;
        if (bgq == IDYES) {
            g_bgConn            = g_conn;
            g_bgImportChunks    = std::move(chunks);
            g_bgImportHasHeader = hasHeader;
            g_bgImportSchema    = schema;
            g_bgImportPrefix    = prefix;
            g_bgFile.clear();
            bgLaunchImport(hwnd);
            setStatus("Background import started...");
            return;
        }
    }

    std::string report; int made = 0;
    for (auto& c : chunks) {
        std::string base = prefix.empty() ? sanitizeColName(c.first, 0) : sanitizeColName(prefix, 0);
        std::string t = importRowsAsTable(g_db, c.second, hasHeader, schema, base, report);
        if (!t.empty()) ++made;
    }

    std::string head = "Created " + std::to_string(made) + " table(s):\n\n";
    MessageBoxA(hwnd, (head + report).c_str(), "Import", made ? MB_ICONINFORMATION : MB_ICONWARNING);
    setStatus(("Import: created " + std::to_string(made) + " table(s).").c_str());
}

// ---- tree (schema browser) quick actions ----
static void treeSelectTop100()
{
    std::string name = selectedObjectName();
    if (name.empty()) return;
    std::string sql = "SELECT * FROM " + name + ";";
    std::string cur = editorText();
    if (cur.find_first_not_of(" \t\r\n") != std::string::npos) addTab();
    SetWindowTextA(g_hEdit, sql.c_str());
    doExecute();
}
static void treeCopyName()
{
    std::string name = selectedObjectName();
    if (name.empty()) return;
    copyTextToClipboard(name);
    setStatus(("Copied: " + name).c_str());
}
static void treeCountRows()
{
    if (!g_db.isConnected()) { setStatus("Connect first."); return; }
    std::string name = selectedObjectName();
    if (name.empty()) return;
    QueryResult r = g_db.execute("SELECT COUNT(*) FROM " + name);
    if (r.ok && !r.rows.empty() && !r.rows[0].empty())
        setStatus((name + ": " + formatNumber(r.rows[0][0]) + " rows").c_str());
    else
        setStatus((name + ": count failed - " + r.message).c_str());
}

// Put a dictionary/monitor query into a fresh tab (if needed) and run it.
static void treeRunDictSql(const std::string &sql)
{
    std::string cur = editorText();
    if (cur.find_first_not_of(" \t\r\n") != std::string::npos) addTab();
    SetWindowTextA(g_hEdit, sql.c_str());
    doExecute();
}
static void treeShowIndexes()
{
    std::string name = selectedObjectName(); if (name.empty()) return;
    std::string up = upperStr(name);
    treeRunDictSql(
        "SELECT i.index_name, i.uniqueness, i.status,\n"
        "       LISTAGG(c.column_name, ', ') WITHIN GROUP (ORDER BY c.column_position) AS columns\n"
        "FROM   user_indexes i\n"
        "JOIN   user_ind_columns c ON c.index_name = i.index_name\n"
        "WHERE  i.table_name = '" + up + "'\n"
        "GROUP  BY i.index_name, i.uniqueness, i.status\n"
        "ORDER  BY i.index_name;");
}
static void treeShowConstraints()
{
    std::string name = selectedObjectName(); if (name.empty()) return;
    std::string up = upperStr(name);
    treeRunDictSql(
        "SELECT c.constraint_name,\n"
        "       DECODE(c.constraint_type,'P','PRIMARY KEY','R','FOREIGN KEY','U','UNIQUE','C','CHECK',c.constraint_type) AS type,\n"
        "       c.status,\n"
        "       (SELECT LISTAGG(cc.column_name, ', ') WITHIN GROUP (ORDER BY cc.position)\n"
        "          FROM user_cons_columns cc WHERE cc.constraint_name = c.constraint_name) AS columns,\n"
        "       c.r_constraint_name AS ref_constraint, c.delete_rule\n"
        "FROM   user_constraints c\n"
        "WHERE  c.table_name = '" + up + "'\n"
        "ORDER  BY c.constraint_type, c.constraint_name;");
}
static void treeShowDeps()
{
    std::string name = selectedObjectName(); if (name.empty()) return;
    std::string up = upperStr(name);
    treeRunDictSql(
        "SELECT 'depends on' AS direction, referenced_type AS object_type,\n"
        "       referenced_owner AS owner, referenced_name AS object_name\n"
        "FROM   user_dependencies WHERE name = '" + up + "'\n"
        "UNION ALL\n"
        "SELECT 'used by', type, USER, name\n"
        "FROM   user_dependencies WHERE referenced_name = '" + up + "'\n"
        "ORDER  BY 1, 4;");
}
// Build a SELECT that serializes any XMLType columns to CLOB so they display as
// readable text (raw XMLType columns can't be fetched as strings by OCI).
static void treeGenXmlSelect()
{
    std::string name = selectedObjectName(); if (name.empty()) return;
    if (!g_db.isConnected()) { setStatus("Connect first."); return; }
    std::string up = upperStr(name);
    QueryResult r = g_db.execute(
        "SELECT column_name, data_type FROM user_tab_columns "
        "WHERE table_name='" + up + "' ORDER BY column_id");
    if (!r.ok || r.rows.empty()) { setStatus(("Could not read columns for " + name).c_str()); return; }
    std::string cols; int xmlCount = 0;
    for (size_t i = 0; i < r.rows.size(); ++i) {
        const std::string &c = r.rows[i][0];
        std::string ty = r.rows[i].size() > 1 ? r.rows[i][1] : "";
        if (!cols.empty()) cols += ",\n";
        if (ty.find("XMLTYPE") != std::string::npos) {
            cols += "    XMLSERIALIZE(CONTENT a.\"" + c + "\" AS CLOB) AS \"" + c + "\"";
            xmlCount++;
        } else {
            cols += "    a.\"" + c + "\"";
        }
    }
    std::string sql = "SELECT\n" + cols + "\nFROM \"" + up + "\" a;\n";
    std::string cur = editorText();
    if (cur.find_first_not_of(" \t\r\n") != std::string::npos) addTab();
    SetWindowTextA(g_hEdit, sql.c_str());
    if (g_prefs.highlight) applySyntax(g_hEdit);
    if (g_activeTab >= 0) { g_tabs[g_activeTab]->dirty = true; updateTabLabel(g_activeTab); }
    if (xmlCount > 0)
        setStatus(("Generated XML-safe SELECT - " + std::to_string(xmlCount) +
                   " XMLType column(s) serialized to CLOB. Review and run it.").c_str());
    else
        setStatus("No XMLType columns found - generated a plain column-list SELECT. Review and run it.");
}
static void showActiveSessions()
{
    if (!g_db.isConnected()) { setStatus("Connect first."); return; }
    treeRunDictSql(
        "SELECT sid, serial# AS serial, username, status, osuser, machine, program,\n"
        "       module, sql_id, TO_CHAR(logon_time,'YYYY-MM-DD HH24:MI') AS logon_time,\n"
        "       blocking_session\n"
        "FROM   v$session\n"
        "WHERE  type = 'USER'\n"
        "ORDER  BY status, username;");
}
static void showLocks()
{
    if (!g_db.isConnected()) { setStatus("Connect first."); return; }
    treeRunDictSql(
        "SELECT s.sid, s.serial# AS serial, s.username, s.status, s.blocking_session,\n"
        "       s.event, s.seconds_in_wait AS sec_wait, s.sql_id\n"
        "FROM   v$session s\n"
        "WHERE  s.blocking_session IS NOT NULL\n"
        "    OR s.sid IN (SELECT blocking_session FROM v$session WHERE blocking_session IS NOT NULL)\n"
        "ORDER  BY s.blocking_session NULLS FIRST, s.sid;");
}

// Run the current statement after prompting for any :bind placeholders.
// A value of NULL (or empty) becomes NULL; a value starting with '=' is used as
// a raw SQL expression (e.g. "=SYSDATE"); anything else is a quoted literal.
// ---- Schema compare (two owners reachable from this connection) -----------
static std::string g_scA, g_scB; static int g_scMode = 0; static bool g_scDiff = true;
static std::string sanitizeOwner(const std::string &s)
{
    std::string o;
    for (char c : upperStr(s))
        if (isalnum((unsigned char)c) || c == '_' || c == '$' || c == '#') o += c;
    return o;
}
// Build a single FULL-OUTER-JOIN query that diffs two schemas via the data dictionary.
static std::string buildSchemaCompareSql(const std::string &aIn, const std::string &bIn,
                                         int mode, bool diffOnly)
{
    std::string a = sanitizeOwner(aIn), b = sanitizeOwner(bIn);
    if (a.empty() || b.empty()) return "";
    if (mode == 0) {
        std::string sql =
          "SELECT object_type, object_name, presence FROM (\n"
          "  SELECT NVL(a.object_type,b.object_type) object_type,\n"
          "         NVL(a.object_name,b.object_name) object_name,\n"
          "         CASE WHEN a.object_name IS NULL THEN '" + b + " only'\n"
          "              WHEN b.object_name IS NULL THEN '" + a + " only'\n"
          "              ELSE 'both' END presence\n"
          "  FROM (SELECT object_type,object_name FROM all_objects WHERE owner='" + a + "') a\n"
          "  FULL OUTER JOIN (SELECT object_type,object_name FROM all_objects WHERE owner='" + b + "') b\n"
          "    ON a.object_type=b.object_type AND a.object_name=b.object_name\n"
          ")\n";
        if (diffOnly) sql += "WHERE presence <> 'both'\n";
        sql += "ORDER BY object_type, object_name;";
        return sql;
    } else {
        std::string sql =
          "SELECT table_name, column_name, a_type, b_type, a_len, b_len, a_null, b_null, status FROM (\n"
          "  SELECT NVL(a.table_name,b.table_name) table_name,\n"
          "         NVL(a.column_name,b.column_name) column_name,\n"
          "         a.data_type a_type, b.data_type b_type,\n"
          "         a.data_length a_len, b.data_length b_len,\n"
          "         a.nullable a_null, b.nullable b_null,\n"
          "         CASE WHEN a.column_name IS NULL THEN '" + b + " only'\n"
          "              WHEN b.column_name IS NULL THEN '" + a + " only'\n"
          "              WHEN NVL(a.data_type,'~')<>NVL(b.data_type,'~')\n"
          "                OR NVL(a.data_length,-1)<>NVL(b.data_length,-1)\n"
          "                OR NVL(a.data_precision,-1)<>NVL(b.data_precision,-1)\n"
          "                OR NVL(a.data_scale,-1)<>NVL(b.data_scale,-1)\n"
          "                OR NVL(a.nullable,'~')<>NVL(b.nullable,'~') THEN 'DIFF'\n"
          "              ELSE 'same' END status\n"
          "  FROM (SELECT * FROM all_tab_columns WHERE owner='" + a + "') a\n"
          "  FULL OUTER JOIN (SELECT * FROM all_tab_columns WHERE owner='" + b + "') b\n"
          "    ON a.table_name=b.table_name AND a.column_name=b.column_name\n"
          ")\n";
        if (diffOnly) sql += "WHERE status <> 'same'\n";
        sql += "ORDER BY table_name, column_name;";
        return sql;
    }
}
static INT_PTR CALLBACK SchemaCmpProc(HWND dlg, UINT msg, WPARAM wp, LPARAM)
{
    switch (msg) {
    case WM_INITDIALOG:
        SetDlgItemTextA(dlg, IDC_SC_A, g_scA.c_str());
        SetDlgItemTextA(dlg, IDC_SC_B, g_scB.c_str());
        CheckRadioButton(dlg, IDC_SC_OBJ, IDC_SC_COL, g_scMode == 0 ? IDC_SC_OBJ : IDC_SC_COL);
        CheckDlgButton(dlg, IDC_SC_DIFF, g_scDiff ? BST_CHECKED : BST_UNCHECKED);
        SetFocus(GetDlgItem(dlg, IDC_SC_A));
        return FALSE;
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            char a[128] = {0}, b[128] = {0};
            GetDlgItemTextA(dlg, IDC_SC_A, a, sizeof(a));
            GetDlgItemTextA(dlg, IDC_SC_B, b, sizeof(b));
            g_scA = a; g_scB = b;
            g_scMode = (IsDlgButtonChecked(dlg, IDC_SC_COL) == BST_CHECKED) ? 1 : 0;
            g_scDiff = (IsDlgButtonChecked(dlg, IDC_SC_DIFF) == BST_CHECKED);
            EndDialog(dlg, IDOK); return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { EndDialog(dlg, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}
static void doSchemaCompare()
{
    if (!g_db.isConnected()) { setStatus("Connect first."); return; }
    HINSTANCE hInst = (HINSTANCE)GetWindowLongPtr(g_hMain, GWLP_HINSTANCE);
    if (DialogBoxA(hInst, MAKEINTRESOURCEA(IDD_SCHEMACMP), g_hMain, SchemaCmpProc) != IDOK) return;
    std::string sql = buildSchemaCompareSql(g_scA, g_scB, g_scMode, g_scDiff);
    if (sql.empty()) { setStatus("Enter both schema (owner) names."); return; }
    treeRunDictSql(sql);
    setStatus("Schema compare complete (see grid).");
}

// ===================== ER / data-model diagram =============================
// Renders table boxes + foreign-key relationship lines on a scrollable GDI+
// canvas. Boxes can be dragged; the empty canvas pans; Ctrl+S / right-click
// saves the whole diagram as an image.
namespace dper {
using namespace Gdiplus;

static std::wstring erW(const std::string &s) {
    int n = MultiByteToWideChar(CP_ACP, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_ACP, 0, s.c_str(), -1, &w[0], n);
    return w;
}
static std::string erTypeStr(const std::string &dt, const std::string &len,
                             const std::string &prec, const std::string &scale) {
    int L = atoi(len.c_str()), P = atoi(prec.c_str()), S = atoi(scale.c_str());
    if (dt == "NUMBER") { if (P > 0) { std::string t = "NUMBER(" + std::to_string(P);
        if (S > 0) t += "," + std::to_string(S); return t + ")"; } return "NUMBER"; }
    if (dt == "VARCHAR2" || dt == "CHAR" || dt == "NVARCHAR2" || dt == "NCHAR" || dt == "RAW")
        return dt + "(" + std::to_string(L) + ")";
    return dt;
}
struct ErCol { std::string name, type; bool pk = false; };
struct ErTable { std::string name; std::vector<ErCol> cols; int x = 0, y = 0, w = 210, h = 60; };
struct ErEdge { int from = 0, to = 0; };   // from = child (FK), to = parent (referenced)
struct ErModel {
    std::vector<ErTable> tables; std::vector<ErEdge> edges; std::string title;
    int scrollX = 0, scrollY = 0;
    int dragIndex = -1; bool panning = false;
    int lastX = 0, lastY = 0, dragOffX = 0, dragOffY = 0;
};

static const int kColCap = 18;
static void erLayout(ErModel *m) {
    int N = (int)m->tables.size();
    int gap = 30, gapX = 40, gapY = 40;
    int cols = (int)std::ceil(std::sqrt((double)(N < 1 ? 1 : N))); if (cols < 1) cols = 1;
    int x = gap, y = gap, rowH = 0, c = 0;
    for (int i = 0; i < N; i++) {
        ErTable &t = m->tables[i];
        int shown = (int)t.cols.size(); if (shown > kColCap) shown = kColCap;
        int extra = ((int)t.cols.size() > kColCap) ? 1 : 0;
        t.w = 210; t.h = 24 + (shown + extra) * 15 + 6;
        t.x = x; t.y = y;
        x += t.w + gapX; if (t.h > rowH) rowH = t.h; c++;
        if (c >= cols) { c = 0; x = gap; y += rowH + gapY; rowH = 0; }
    }
}
static void erBounds(ErModel *m, int &W, int &H) {
    W = 200; H = 200;
    for (auto &t : m->tables) { if (t.x + t.w + 40 > W) W = t.x + t.w + 40;
        if (t.y + t.h + 40 > H) H = t.y + t.h + 40; }
}
static void erBorderPoint(const ErTable &t, double tx, double ty, double &ox, double &oy) {
    double cx = t.x + t.w / 2.0, cy = t.y + t.h / 2.0, dx = tx - cx, dy = ty - cy;
    if (dx == 0 && dy == 0) { ox = cx; oy = cy; return; }
    double sx = (std::fabs(dx) > 1e-9) ? (t.w / 2.0) / std::fabs(dx) : 1e18;
    double sy = (std::fabs(dy) > 1e-9) ? (t.h / 2.0) / std::fabs(dy) : 1e18;
    double s = sx < sy ? sx : sy; ox = cx + dx * s; oy = cy + dy * s;
}
static void erDraw(Graphics &g, ErModel *m, int ox, int oy) {
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
    g.Clear(Color(255, 250, 250, 252));
    Font titleF(L"Segoe UI", 9, FontStyleBold, UnitPoint);
    Font colF(L"Segoe UI", 8, FontStyleRegular, UnitPoint);
    Font pkF(L"Segoe UI", 8, FontStyleBold, UnitPoint);
    Font noteF(L"Segoe UI", 7, FontStyleItalic, UnitPoint);
    SolidBrush white(Color(255, 255, 255, 255)), dark(Color(255, 40, 40, 45));
    SolidBrush titleBg(Color(255, 30, 110, 200)), bodyBg(Color(255, 255, 255, 255));
    SolidBrush gray(Color(255, 120, 120, 130));
    Pen border(Color(255, 170, 175, 185), 1.0f);
    Pen edgePen(Color(255, 90, 140, 200), 1.6f);
    SolidBrush arrow(Color(255, 60, 110, 170));
    StringFormat fmt; fmt.SetTrimming(StringTrimmingEllipsisCharacter);
    fmt.SetFormatFlags(StringFormatFlagsNoWrap);

    // edges first (under the boxes)
    for (auto &e : m->edges) {
        if (e.from < 0 || e.to < 0 || e.from >= (int)m->tables.size() || e.to >= (int)m->tables.size()) continue;
        ErTable &a = m->tables[e.from], &b = m->tables[e.to];
        double acx = a.x + a.w / 2.0, acy = a.y + a.h / 2.0;
        double bcx = b.x + b.w / 2.0, bcy = b.y + b.h / 2.0;
        double ax, ay, bx, by;
        erBorderPoint(a, bcx, bcy, ax, ay);
        erBorderPoint(b, acx, acy, bx, by);
        g.DrawLine(&edgePen, (REAL)(ax - ox), (REAL)(ay - oy), (REAL)(bx - ox), (REAL)(by - oy));
        // arrowhead pointing at the parent (b)
        double dx = bx - ax, dy = by - ay, len = std::sqrt(dx * dx + dy * dy); if (len < 1) len = 1;
        double ux = dx / len, uy = dy / len, sz = 9;
        PointF tip((REAL)(bx - ox), (REAL)(by - oy));
        PointF p1((REAL)(bx - ox - ux * sz - uy * sz * 0.5), (REAL)(by - oy - uy * sz + ux * sz * 0.5));
        PointF p2((REAL)(bx - ox - ux * sz + uy * sz * 0.5), (REAL)(by - oy - uy * sz - ux * sz * 0.5));
        PointF tri[3] = { tip, p1, p2 }; g.FillPolygon(&arrow, tri, 3);
    }
    // boxes
    for (auto &t : m->tables) {
        REAL bx = (REAL)(t.x - ox), by = (REAL)(t.y - oy);
        RectF box(bx, by, (REAL)t.w, (REAL)t.h);
        g.FillRectangle(&bodyBg, box); g.DrawRectangle(&border, box);
        RectF title(bx, by, (REAL)t.w, 22); g.FillRectangle(&titleBg, title);
        RectF tlt(bx + 6, by + 4, (REAL)t.w - 12, 16);
        g.DrawString(erW(t.name).c_str(), -1, &titleF, tlt, &fmt, &white);
        int yy = t.y + 24, shown = 0;
        for (auto &c : t.cols) {
            if (shown >= kColCap) break;
            std::string s = (c.pk ? "* " : "   ") + c.name + "  " + c.type;
            RectF cr(bx + 6, (REAL)(yy - oy), (REAL)t.w - 12, 14);
            g.DrawString(erW(s).c_str(), -1, c.pk ? &pkF : &colF, cr, &fmt, &dark);
            yy += 15; shown++;
        }
        if ((int)t.cols.size() > kColCap) {
            RectF cr(bx + 6, (REAL)(yy - oy), (REAL)t.w - 12, 14);
            std::string more = "(+" + std::to_string((int)t.cols.size() - kColCap) + " more columns)";
            g.DrawString(erW(more).c_str(), -1, &noteF, cr, &fmt, &gray);
        }
    }
}
// Build the model for a set of (uppercase) table names.
static ErModel *erLoad(const std::set<std::string> &names, const std::string &title) {
    if (names.empty()) return nullptr;
    ErModel *m = new ErModel(); m->title = title;
    std::map<std::string, int> idx;
    QueryResult cr = g_db.execute(
        "SELECT table_name, column_name, data_type, data_length, data_precision, data_scale "
        "FROM user_tab_columns ORDER BY table_name, column_id");
    for (auto &row : cr.rows) {
        if (row.size() < 3) continue;
        if (!names.count(row[0])) continue;
        int ti;
        auto it = idx.find(row[0]);
        if (it == idx.end()) { ti = (int)m->tables.size(); idx[row[0]] = ti; ErTable t; t.name = row[0]; m->tables.push_back(t); }
        else ti = it->second;
        ErCol c; c.name = row[1];
        c.type = erTypeStr(row[2], row.size() > 3 ? row[3] : "", row.size() > 4 ? row[4] : "", row.size() > 5 ? row[5] : "");
        m->tables[ti].cols.push_back(c);
    }
    // primary keys
    QueryResult pk = g_db.execute(
        "SELECT cc.table_name, cc.column_name FROM user_constraints c "
        "JOIN user_cons_columns cc ON cc.constraint_name=c.constraint_name "
        "WHERE c.constraint_type='P'");
    for (auto &row : pk.rows) {
        if (row.size() < 2 || !idx.count(row[0])) continue;
        ErTable &t = m->tables[idx[row[0]]];
        for (auto &c : t.cols) if (c.name == row[1]) { c.pk = true; break; }
    }
    // foreign keys (child -> parent), both ends in the set
    QueryResult fk = g_db.execute(
        "SELECT c.table_name, rc.table_name FROM user_constraints c "
        "JOIN user_constraints rc ON rc.constraint_name=c.r_constraint_name "
        "WHERE c.constraint_type='R'");
    for (auto &row : fk.rows) {
        if (row.size() < 2) continue;
        if (!idx.count(row[0]) || !idx.count(row[1])) continue;
        ErEdge e; e.from = idx[row[0]]; e.to = idx[row[1]]; m->edges.push_back(e);
    }
    if (m->tables.empty()) { delete m; return nullptr; }
    erLayout(m);
    return m;
}
static void erClamp(ErModel *m, HWND h) {
    RECT rc; GetClientRect(h, &rc); int W, H; erBounds(m, W, H);
    int mx = W - rc.right; if (mx < 0) mx = 0; int my = H - rc.bottom; if (my < 0) my = 0;
    if (m->scrollX < 0) m->scrollX = 0; if (m->scrollX > mx) m->scrollX = mx;
    if (m->scrollY < 0) m->scrollY = 0; if (m->scrollY > my) m->scrollY = my;
}
static void erUpdateScroll(HWND h, ErModel *m) {
    RECT rc; GetClientRect(h, &rc); int W, H; erBounds(m, W, H);
    SCROLLINFO si; ZeroMemory(&si, sizeof(si)); si.cbSize = sizeof(si);
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin = 0; si.nMax = W; si.nPage = rc.right; si.nPos = m->scrollX; SetScrollInfo(h, SB_HORZ, &si, TRUE);
    si.nMax = H; si.nPage = rc.bottom; si.nPos = m->scrollY; SetScrollInfo(h, SB_VERT, &si, TRUE);
}
static void erSaveImage(HWND h, ErModel *m) {
    char path[MAX_PATH] = "diagram.png";
    OPENFILENAMEA ofn; ZeroMemory(&ofn, sizeof(ofn)); ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = h; ofn.lpstrFilter = "PNG\0*.png\0BMP\0*.bmp\0JPEG\0*.jpg\0";
    ofn.lpstrFile = path; ofn.nMaxFile = MAX_PATH; ofn.lpstrDefExt = "png";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!GetSaveFileNameA(&ofn)) return;
    std::string p = path; const WCHAR *mime = L"image/png";
    auto ew = [&](const char *e){ size_t n = strlen(e); return p.size() >= n && _stricmp(p.c_str() + p.size() - n, e) == 0; };
    if (ew(".bmp")) mime = L"image/bmp"; else if (ew(".jpg") || ew(".jpeg")) mime = L"image/jpeg";
    int W, H; erBounds(m, W, H);
    Bitmap bmp(W, H, PixelFormat32bppARGB);
    { Graphics g(&bmp); erDraw(g, m, 0, 0); }
    CLSID clsid;
    if (getEncoderClsid(mime, &clsid) < 0) { MessageBoxA(h, "Image encoder not available.", "Save", MB_ICONERROR); return; }
    std::wstring wp = erW(p);
    if (bmp.Save(wp.c_str(), &clsid, nullptr) != Ok) MessageBoxA(h, "Could not save the image.", "Save", MB_ICONERROR);
}
static int erHit(ErModel *m, int lx, int ly) {
    for (int i = (int)m->tables.size() - 1; i >= 0; --i) {
        ErTable &t = m->tables[i];
        if (lx >= t.x && lx <= t.x + t.w && ly >= t.y && ly <= t.y + t.h) return i;
    }
    return -1;
}
static LRESULT CALLBACK ErWndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    ErModel *m = (ErModel *)GetWindowLongPtr(h, GWLP_USERDATA);
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bm = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HBITMAP ob = (HBITMAP)SelectObject(mem, bm);
        { Graphics g(mem); if (m) erDraw(g, m, m->scrollX, m->scrollY); }
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, ob); DeleteObject(bm); DeleteDC(mem);
        EndPaint(h, &ps); return 0;
    }
    case WM_SIZE: if (m) { erClamp(m, h); erUpdateScroll(h, m); } InvalidateRect(h, nullptr, FALSE); return 0;
    case WM_VSCROLL: case WM_HSCROLL: {
        if (!m) return 0; bool vert = (msg == WM_VSCROLL); int bar = vert ? SB_VERT : SB_HORZ;
        SCROLLINFO si; ZeroMemory(&si, sizeof(si)); si.cbSize = sizeof(si); si.fMask = SIF_ALL;
        GetScrollInfo(h, bar, &si); int pos = si.nPos;
        switch (LOWORD(wp)) {
        case SB_LINEUP: pos -= 30; break; case SB_LINEDOWN: pos += 30; break;
        case SB_PAGEUP: pos -= si.nPage; break; case SB_PAGEDOWN: pos += si.nPage; break;
        case SB_THUMBTRACK: case SB_THUMBPOSITION: pos = si.nTrackPos; break;
        }
        if (vert) m->scrollY = pos; else m->scrollX = pos; erClamp(m, h);
        si.fMask = SIF_POS; si.nPos = vert ? m->scrollY : m->scrollX; SetScrollInfo(h, bar, &si, TRUE);
        InvalidateRect(h, nullptr, FALSE); return 0;
    }
    case WM_MOUSEWHEEL: if (m) { int d = GET_WHEEL_DELTA_WPARAM(wp); m->scrollY -= (d / WHEEL_DELTA) * 40;
        erClamp(m, h); erUpdateScroll(h, m); InvalidateRect(h, nullptr, FALSE); } return 0;
    case WM_LBUTTONDOWN: if (m) {
        int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
        int lx = mx + m->scrollX, ly = my + m->scrollY; int hit = erHit(m, lx, ly);
        if (hit >= 0) { m->dragIndex = hit; m->dragOffX = lx - m->tables[hit].x; m->dragOffY = ly - m->tables[hit].y; }
        else { m->panning = true; m->lastX = mx; m->lastY = my; }
        SetCapture(h);
    } return 0;
    case WM_MOUSEMOVE: if (m && (m->dragIndex >= 0 || m->panning)) {
        int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
        if (m->dragIndex >= 0) { int lx = mx + m->scrollX, ly = my + m->scrollY;
            m->tables[m->dragIndex].x = lx - m->dragOffX; if (m->tables[m->dragIndex].x < 0) m->tables[m->dragIndex].x = 0;
            m->tables[m->dragIndex].y = ly - m->dragOffY; if (m->tables[m->dragIndex].y < 0) m->tables[m->dragIndex].y = 0; }
        else { m->scrollX += (m->lastX - mx); m->scrollY += (m->lastY - my); m->lastX = mx; m->lastY = my; erClamp(m, h); erUpdateScroll(h, m); }
        InvalidateRect(h, nullptr, FALSE);
    } return 0;
    case WM_LBUTTONUP: if (m) { m->dragIndex = -1; m->panning = false; ReleaseCapture(); erUpdateScroll(h, m); } return 0;
    case WM_RBUTTONUP: {
        HMENU pm = CreatePopupMenu();
        AppendMenuA(pm, MF_STRING, 1, "Save as image...\tCtrl+S");
        AppendMenuA(pm, MF_STRING, 2, "Auto-layout");
        AppendMenuA(pm, MF_STRING, 3, "Reset scroll");
        POINT pt; GetCursorPos(&pt);
        int sel = TrackPopupMenu(pm, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, h, nullptr);
        DestroyMenu(pm);
        if (m && sel == 1) erSaveImage(h, m);
        else if (m && sel == 2) { erLayout(m); m->scrollX = m->scrollY = 0; erUpdateScroll(h, m); InvalidateRect(h, nullptr, FALSE); }
        else if (m && sel == 3) { m->scrollX = m->scrollY = 0; erUpdateScroll(h, m); InvalidateRect(h, nullptr, FALSE); }
        return 0;
    }
    case WM_KEYDOWN: if (m && wp == 'S' && (GetKeyState(VK_CONTROL) & 0x8000)) { erSaveImage(h, m); return 0; } break;
    case WM_DESTROY: { delete m; SetWindowLongPtr(h, GWLP_USERDATA, 0); return 0; }
    }
    return DefWindowProc(h, msg, wp, lp);
}
static void erOpen(ErModel *m) {
    static bool regd = false; HINSTANCE hInst = GetModuleHandle(nullptr);
    if (!regd) {
        WNDCLASSA wc; ZeroMemory(&wc, sizeof(wc));
        wc.lpfnWndProc = ErWndProc; wc.hInstance = hInst; wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1); wc.lpszClassName = "DPERDiagram";
        wc.hIcon = LoadIconA(hInst, MAKEINTRESOURCEA(IDI_APPICON));
        RegisterClassA(&wc); regd = true;
    }
    std::string cap = m->title + "   -   drag tables, drag canvas to pan, Ctrl+S to save";
    HWND w = CreateWindowExA(0, "DPERDiagram", cap.c_str(),
        WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_HSCROLL | WS_VSCROLL,
        CW_USEDEFAULT, CW_USEDEFAULT, 820, 600, nullptr, nullptr, hInst, nullptr);
    SetWindowLongPtr(w, GWLP_USERDATA, (LONG_PTR)m);
    erUpdateScroll(w, m);
    InvalidateRect(w, nullptr, TRUE);
}
} // namespace dper

// Build a relationship diagram for the whole schema (capped for readability).
static void doErDiagramSchema()
{
    if (!g_db.isConnected()) { setStatus("Connect first."); return; }
    QueryResult t = g_db.execute("SELECT table_name FROM user_tables ORDER BY table_name");
    if (!t.ok || t.rows.empty()) { setStatus("No tables found in this schema."); return; }
    std::set<std::string> names; const int cap = 60; bool capped = false;
    for (auto &row : t.rows) { if ((int)names.size() >= cap) { capped = true; break; } if (!row.empty()) names.insert(row[0]); }
    dper::ErModel *m = dper::erLoad(names, "ER Diagram - schema");
    if (!m) { setStatus("Could not build the diagram."); return; }
    dper::erOpen(m);
    setStatus(capped ? "ER diagram (showing first 60 tables)." : "ER diagram opened.");
}
// Build a diagram for one table plus its immediate FK neighbours.
static void doErDiagramTable()
{
    if (!g_db.isConnected()) { setStatus("Connect first."); return; }
    std::string name = selectedObjectName(); if (name.empty()) { setStatus("Select a table first."); return; }
    std::string up = upperStr(name);
    std::set<std::string> names; names.insert(up);
    QueryResult fk = g_db.execute(
        "SELECT c.table_name, rc.table_name FROM user_constraints c "
        "JOIN user_constraints rc ON rc.constraint_name=c.r_constraint_name "
        "WHERE c.constraint_type='R' AND (c.table_name='" + up + "' OR rc.table_name='" + up + "')");
    for (auto &row : fk.rows) { if (row.size() < 2) continue; names.insert(row[0]); names.insert(row[1]); }
    dper::ErModel *m = dper::erLoad(names, "ER Diagram - " + up + " (+ related)");
    if (!m) { setStatus("Could not build the diagram."); return; }
    dper::erOpen(m);
    setStatus(("ER diagram for " + up + " (" + std::to_string((int)names.size()) + " tables).").c_str());
}

// ===================== SQL -> plain-English explainer =====================
namespace dpexplain {
using std::string; using std::vector;
static bool isWord(char c){ return isalnum((unsigned char)c)||c=='_'||c=='$'||c=='#'; }
static string upperCopy(const string&s){ string o=s; for(char&c:o)c=(char)toupper((unsigned char)c); return o; }
static string trimc(const string&s){ size_t a=s.find_first_not_of(" \t\r\n"); if(a==string::npos)return ""; size_t b=s.find_last_not_of(" \t\r\n"); return s.substr(a,b-a+1); }
static bool isWord2(char c){ return isalnum((unsigned char)c)||c=='_'||c=='$'||c=='#'; }
static string stripBY(const string&s){ string u=s; for(char&c:u)c=(char)toupper((unsigned char)c); size_t p=u.find_first_not_of(" \t\r\n"); if(p!=string::npos&&p+2<=u.size()&&u.compare(p,2,"BY")==0&&(p+2>=u.size()||!isWord2(u[p+2]))) return trimc(s.substr(p+2)); return trimc(s); }

// Replace string literals and comments with spaces (same length) so keyword
// scanning never trips over text inside them.
static string maskLiterals(const string& s){
    string m=s; int n=(int)s.size();
    for(int i=0;i<n;){
        if(s[i]=='\''){ m[i]=' '; i++; while(i<n){ if(s[i]=='\''){ if(i+1<n&&s[i+1]=='\''){m[i]=' ';m[i+1]=' ';i+=2;continue;} m[i]=' ';i++;break;} m[i]=' ';i++; } }
        else if(s[i]=='"'){ m[i]=' '; i++; while(i<n&&s[i]!='"'){m[i]=' ';i++;} if(i<n){m[i]=' ';i++;} }
        else if(s[i]=='-'&&i+1<n&&s[i+1]=='-'){ while(i<n&&s[i]!='\n'){m[i]=' ';i++;} }
        else if(s[i]=='/'&&i+1<n&&s[i+1]=='*'){ m[i]=' ';m[i+1]=' ';i+=2; while(i+1<n&&!(s[i]=='*'&&s[i+1]=='/')){m[i]=' ';i++;} if(i+1<n){m[i]=' ';m[i+1]=' ';i+=2;} }
        else i++;
    }
    return m;
}
// Find keyword kw (already uppercase) as a whole word at paren depth 0, from 'from'.
static int findKw(const string& umask, const string& kw, int from=0){
    int depth=0, n=(int)umask.size(), k=(int)kw.size();
    for(int i=from;i<n;++i){
        char c=umask[i];
        if(c=='(') {depth++; continue;}
        if(c==')'){ if(depth>0)depth--; continue;}
        if(depth!=0) continue;
        if(i+k<=n && umask.compare(i,k,kw)==0){
            char b=(i==0)?' ':umask[i-1]; char a=(i+k>=n)?' ':umask[i+k];
            if(!isWord(b)&&!isWord(a)) return i;
        }
    }
    return -1;
}
// split on commas at depth 0
static vector<string> splitTop(const string& s){
    vector<string> out; int depth=0; size_t st=0;
    string m=maskLiterals(s);
    for(size_t i=0;i<s.size();++i){ char c=m[i]; if(c=='(')depth++; else if(c==')'){if(depth>0)depth--;} else if(c==','&&depth==0){ out.push_back(trimc(s.substr(st,i-st))); st=i+1; } }
    out.push_back(trimc(s.substr(st))); return out;
}
// approximate English rewrite of a condition expression
static string toWords(const string& s){
    string u=" "+s+" "; string out; // work with padded for boundary replace
    auto repl=[&](const char*a,const char*b){ string A=a; size_t p=0; while((p=u.find(A,p))!=string::npos){ u.replace(p,A.size(),b); p+=string(b).size(); } };
    repl(" >= "," is at least "); repl(" <= "," is at most "); repl(" <> "," is not equal to ");
    repl(" != "," is not equal to "); repl(" = "," equals "); repl(" > "," is greater than "); repl(" < "," is less than ");
    // keyword-ish (uppercase variants); do case-insensitively by scanning
    return trimc(u);
}
static string countWord(int n){ return std::to_string(n); }

static string explainSql(const string& sqlIn){
    string sql=trimc(sqlIn);
    if(sql.empty()) return "(nothing to explain)";
    string mask=maskLiterals(sql); string um=upperCopy(mask);
    // leading keyword
    size_t ws=um.find_first_not_of(" \t\r\n("); // skip leading '(' for wrapped selects
    string head; for(size_t i=ws;i<um.size()&&isWord(um[i]);++i) head+=um[i];
    string out;
    auto line=[&](const string&s){ out+=s; out+="\r\n"; };

    auto clause=[&](int a,int b)->string{ if(a<0)return ""; if(b<0||b<a)b=(int)sql.size(); return trimc(sql.substr(a,b-a)); };

    if(head=="SELECT"||head=="WITH"){
        if(head=="WITH") line("Statement type: SELECT with a WITH clause (common table expressions)");
        else             line("Statement type: SELECT (read-only query)");
        int selKw = findKw(um,"SELECT");
        int fromP = findKw(um,"FROM", selKw<0?0:selKw+6);
        int whereP= fromP<0?-1:findKw(um,"WHERE",fromP);
        int groupP= fromP<0?-1:findKw(um,"GROUP",fromP);
        int havP  = fromP<0?-1:findKw(um,"HAVING",fromP);
        int ordP  = fromP<0?-1:findKw(um,"ORDER",fromP);
        int startP= fromP<0?-1:findKw(um,"START",fromP);
        int connP = fromP<0?-1:findKw(um,"CONNECT",fromP);
        int fetchP= fromP<0?-1:findKw(um,"FETCH",fromP);
        int offP  = fromP<0?-1:findKw(um,"OFFSET",fromP);
        std::vector<int> bounds={whereP,groupP,havP,ordP,startP,connP,fetchP,offP};
        auto nextBound=[&](int after)->int{ int m=-1; for(int b:bounds) if(b>after&&(m<0||b<m))m=b; return m; };
        int dPos=findKw(um,"DISTINCT",selKw+6);
        bool distinct = dPos>=0 && (fromP<0||dPos<fromP);
        int selStart=selKw+6;
        string sel=clause(selStart, fromP);
        if(distinct){ string su=upperCopy(sel); size_t p=su.find_first_not_of(" \t\r\n"); if(su.compare(p,8,"DISTINCT")==0) sel=trimc(sel.substr(p+8)); }
        if(trimc(sel)=="*"||trimc(sel)=="") line(string("Returns: every column")+(distinct?" (DISTINCT - duplicate rows removed)":""));
        else { auto cols=splitTop(sel); line("Returns: "+countWord((int)cols.size())+" item(s)"+(distinct?" (DISTINCT)":"")+": "+sel); }
        string su=upperCopy(sel);
        if(su.find("COUNT(")!=string::npos||su.find("SUM(")!=string::npos||su.find("AVG(")!=string::npos||su.find("MIN(")!=string::npos||su.find("MAX(")!=string::npos)
            line("  - uses aggregate function(s) (COUNT/SUM/AVG/MIN/MAX)");
        string fromc=clause(fromP<0?-1:fromP+4, nextBound(fromP));
        if(!fromc.empty()){
            string fu=upperCopy(maskLiterals(fromc));
            if(fu.find("JOIN")!=string::npos){
                string jt;
                if(fu.find("LEFT")!=string::npos)  jt+="LEFT ";
                if(fu.find("RIGHT")!=string::npos) jt+="RIGHT ";
                if(fu.find("FULL")!=string::npos)  jt+="FULL ";
                if(fu.find("CROSS")!=string::npos) jt+="CROSS ";
                line("From / joins: "+fromc);
                line("  - contains explicit "+(jt.empty()?string("(inner) "):jt)+"join(s)");
            } else {
                auto tabs=splitTop(fromc);
                line("From: "+fromc+(tabs.size()>1?("  ("+countWord((int)tabs.size())+" tables - comma/CROSS join)"):""));
            }
        }
        if(whereP>=0){ string w=clause(whereP+5,nextBound(whereP)); line("Filter (WHERE): "+w); string w2=toWords(w); if(trimc(w2)!=trimc(w)) line("  in words: "+w2); }
        else if(fromP>=0) line("Filter (WHERE): none - all rows considered");
        if(startP>=0){ string sw=clause(startP+5,nextBound(startP)); string swu=upperCopy(sw); size_t wp=swu.find_first_not_of(" \t\r\n"); if(wp!=string::npos&&swu.compare(wp,4,"WITH")==0&&(wp+4>=swu.size()||!isWord2(swu[wp+4]))) sw=trimc(sw.substr(wp+4)); line("Hierarchy root (START WITH): "+sw); }
        if(connP>=0) line("Hierarchical walk (CONNECT BY) - follows a parent/child tree");
        if(groupP>=0) line("Grouping (GROUP BY): "+stripBY(clause(groupP+5,nextBound(groupP))));
        if(havP>=0) line("Group filter (HAVING): "+clause(havP+6,nextBound(havP)));
        if(ordP>=0){ string o=stripBY(clause(ordP+5,nextBound(ordP))); string ou=upperCopy(o); string dir = ou.find("DESC")!=string::npos?" (descending)":(ou.find("ASC")!=string::npos?" (ascending)":""); line("Sort (ORDER BY): "+o+dir); }
        if(fetchP>=0) line("Row limit: FETCH clause (only the first N rows / a percentage)");
        if(um.find("ROWNUM")!=string::npos) line("Row limit: uses ROWNUM");
        if(findKw(um,"UNION")>=0) line("Note: combines result sets with UNION");
        if(findKw(um,"INTERSECT")>=0) line("Note: INTERSECT - rows common to both queries");
        if(findKw(um,"MINUS")>=0) line("Note: MINUS - rows in the first query but not the second");
        if(um.find("(SELECT")!=string::npos || um.find("( SELECT")!=string::npos) line("Note: contains a subquery");
        return out;
    }
    if(head=="INSERT"){
        line("Statement type: INSERT (adds rows)");
        int into=findKw(um,"INTO"); int vals=findKw(um,"VALUES");
        int sub=findKw(um,"SELECT");
        // target = word after INTO
        if(into>=0){ int p=into+4; while(p<(int)sql.size()&&isspace((unsigned char)sql[p]))p++; int s=p; while(p<(int)sql.size()&&(isWord(sql[p])||sql[p]=='.'))p++; line("Into table: "+sql.substr(s,p-s)); }
        if(vals>=0) line("Source: a single VALUES row (or rows)");
        else if(sub>=0) line("Source: rows from a sub-SELECT (INSERT ... SELECT)");
        return out;
    }
    if(head=="UPDATE"){
        line("Statement type: UPDATE (changes existing rows)");
        int p=findKw(um,"UPDATE")+6; while(p<(int)sql.size()&&isspace((unsigned char)sql[p]))p++; int s=p; while(p<(int)sql.size()&&(isWord(sql[p])||sql[p]=='.'))p++;
        line("Table: "+sql.substr(s,p-s));
        int setP=findKw(um,"SET"); int whP=findKw(um,"WHERE",setP<0?0:setP);
        if(setP>=0){ string st=clause(setP+3, whP); auto a=splitTop(st); line("Sets "+countWord((int)a.size())+" column(s): "+st); }
        if(whP>=0){ string w=clause(whP+5,-1); line("Only where: "+w); { string w2=toWords(w); if(trimc(w2)!=trimc(w)) line("  in words: "+w2); } }
        else line("** No WHERE clause - this updates EVERY row in the table. **");
        return out;
    }
    if(head=="DELETE"){
        line("Statement type: DELETE (removes rows)");
        int fp=findKw(um,"FROM"); int wp=findKw(um,"WHERE",fp<0?0:fp);
        if(fp>=0){ int p=fp+4; while(p<(int)sql.size()&&isspace((unsigned char)sql[p]))p++; int s=p; while(p<(int)sql.size()&&(isWord(sql[p])||sql[p]=='.'))p++; line("From table: "+sql.substr(s,p-s)); }
        if(wp>=0){ string w=clause(wp+5,-1); line("Only where: "+w); { string w2=toWords(w); if(trimc(w2)!=trimc(w)) line("  in words: "+w2); } }
        else line("** No WHERE clause - this DELETES EVERY row in the table. **");
        return out;
    }
    if(head=="MERGE"){ line("Statement type: MERGE (upsert: insert and/or update from a source)");
        int us=findKw(um,"USING"); if(us>=0){ string u=clause(us+5, findKw(um,"ON",us)); line("Using source: "+u);} return out; }
    if(head=="CREATE"){
        string u2=um; int p=findKw(u2,"CREATE")+6; // next word(s)
        string rest=trimc(sql.substr(p)); string ru=upperCopy(rest);
        string kind="object"; 
        const char* kinds[]={"TABLE","VIEW","MATERIALIZED VIEW","INDEX","SEQUENCE","TRIGGER","PROCEDURE","FUNCTION","PACKAGE","SYNONYM","USER","ROLE",0};
        for(int i=0;kinds[i];++i){ if(ru.find(kinds[i])==0){ kind=kinds[i]; break; } if(ru.find(string("OR REPLACE ")+kinds[i])==0) kind=kinds[i]; }
        line("Statement type: CREATE "+string(kind));
        if(kind=="TABLE"){ int op=rest.find('('); if(op!=(int)string::npos){ string inside=rest.substr(op); int d=0; string body; for(char c:inside){ if(c=='(')d++; else if(c==')'){d--; if(d==0)break;} else if(d==1) body+=c; } auto cols=splitTop(body); line("Defines about "+countWord((int)cols.size())+" column(s)/constraint(s)"); } }
        return out;
    }
    if(head=="DROP"){ line("Statement type: DROP"); line("** Destructive: permanently removes the object. **"); return out; }
    if(head=="TRUNCATE"){ line("Statement type: TRUNCATE"); line("** Destructive: removes ALL rows (cannot be rolled back). **"); return out; }
    if(head=="ALTER"){ line("Statement type: ALTER (changes an object's definition)"); return out; }
    if(head=="GRANT"||head=="REVOKE"){ line("Statement type: "+head+" (privilege change)"); return out; }
    if(head=="COMMIT"){ line("Statement type: COMMIT (saves pending changes permanently)"); return out; }
    if(head=="ROLLBACK"){ line("Statement type: ROLLBACK (discards pending changes)"); return out; }
    if(head=="BEGIN"||head=="DECLARE"){ line("Statement type: PL/SQL block"); return out; }
    line("This is a "+head+" statement. (No detailed breakdown available for this type.)");
    return out;
}

} // namespace dpexplain

// Explain the statement under the caret into the Messages pane.
static void doExplainSql(HWND hwnd)
{
    std::string sql = currentStatement();
    if (trimStr(sql).empty()) { setStatus("Nothing to explain - put the caret in a statement."); return; }
    std::string body = dpexplain::explainSql(sql);
    appendOutput("\n===== Plain-English explanation =====\n" + body);
    if (!g_prefs.captureOutput && g_hMain) {                 // reveal the Messages pane
        g_prefs.captureOutput = true;
        CheckMenuItem(GetMenu(g_hMain), ID_TOGGLE_OUTPUT, MF_BYCOMMAND | MF_CHECKED);
        RECT rc; GetClientRect(g_hMain, &rc);
        SendMessageA(g_hMain, WM_SIZE, 0, MAKELPARAM(rc.right, rc.bottom));
    }
    setStatus("Explained the current statement (see Messages pane).");
}

static void doRunWithBinds()
{
    if (!g_db.isConnected()) { setStatus("Connect first."); return; }
    DWORD a = 0, b = 0; SendMessageA(g_hEdit, EM_GETSEL, (WPARAM)&a, (LPARAM)&b);
    std::string sql;
    if (b > a) { std::string all = editorText(); sql = all.substr(ctrlToByte(all, a), ctrlToByte(all, b) - ctrlToByte(all, a)); }
    else sql = g_prefs.semicolonSep ? currentStatement() : currentParagraph();
    if (trimStr(sql).empty()) { setStatus("Nothing to run."); return; }

    auto isIdent = [](char c) { return isalnum((unsigned char)c) || c == '_'; };
    std::vector<std::string> binds;
    {
        size_t i = 0, n = sql.size(); bool inS = false, inD = false, lc = false, bc = false;
        while (i < n) {
            char c = sql[i];
            if (lc) { if (c == '\n') lc = false; ++i; continue; }
            if (bc) { if (c == '*' && i + 1 < n && sql[i+1] == '/') { bc = false; i += 2; continue; } ++i; continue; }
            if (inS) { if (c == '\'') inS = false; ++i; continue; }
            if (inD) { if (c == '"') inD = false; ++i; continue; }
            if (c == '\'') { inS = true; ++i; continue; }
            if (c == '"') { inD = true; ++i; continue; }
            if (c == '-' && i + 1 < n && sql[i+1] == '-') { lc = true; i += 2; continue; }
            if (c == '/' && i + 1 < n && sql[i+1] == '*') { bc = true; i += 2; continue; }
            if (c == ':' && i + 1 < n && (isalpha((unsigned char)sql[i+1]) || sql[i+1] == '_')) {
                size_t j = i + 1; std::string nm;
                while (j < n && isIdent(sql[j])) nm += sql[j++];
                if (std::find(binds.begin(), binds.end(), nm) == binds.end()) binds.push_back(nm);
                i = j; continue;
            }
            ++i;
        }
    }
    if (binds.empty()) { runScript(sql); return; }

    std::map<std::string, std::string> vals;
    for (auto &bn : binds) {
        std::string v;
        if (!promptText(g_hMain, "Value for :" + bn + "   (NULL, or =expr for raw)", "", v)) return;
        vals[bn] = v;
    }
    std::string out; out.reserve(sql.size() + 32);
    {
        size_t i = 0, n = sql.size(); bool inS = false, inD = false, lc = false, bc = false;
        while (i < n) {
            char c = sql[i];
            if (lc) { out += c; if (c == '\n') lc = false; ++i; continue; }
            if (bc) { out += c; if (c == '*' && i + 1 < n && sql[i+1] == '/') { out += '/'; bc = false; i += 2; continue; } ++i; continue; }
            if (inS) { out += c; if (c == '\'') inS = false; ++i; continue; }
            if (inD) { out += c; if (c == '"') inD = false; ++i; continue; }
            if (c == '\'') { inS = true; out += c; ++i; continue; }
            if (c == '"') { inD = true; out += c; ++i; continue; }
            if (c == '-' && i + 1 < n && sql[i+1] == '-') { lc = true; out += "--"; i += 2; continue; }
            if (c == '/' && i + 1 < n && sql[i+1] == '*') { bc = true; out += "/*"; i += 2; continue; }
            if (c == ':' && i + 1 < n && (isalpha((unsigned char)sql[i+1]) || sql[i+1] == '_')) {
                size_t j = i + 1; std::string nm;
                while (j < n && isIdent(sql[j])) nm += sql[j++];
                auto it = vals.find(nm);
                if (it != vals.end()) {
                    std::string tv = trimStr(it->second);
                    if (tv.empty() || upperStr(tv) == "NULL") out += "NULL";
                    else if (tv[0] == '=') out += tv.substr(1);          // raw expression
                    else out += sqlLiteral(it->second);                 // quoted literal
                } else { out += ':'; out += nm; }
                i = j; continue;
            }
            out += c; ++i;
        }
    }
    runScript(out);
}

enum { ID_COPY_CELL = 40024, ID_COPY_CSV = 40025, ID_COPY_INSERT = 40026, ID_COUNT_ROWS = 40027,
       ID_TREE_SELECT100 = 40028, ID_TREE_COPYNAME = 40029, ID_TREE_COUNT = 40030,
       ID_TREE_INDEXES = 40031, ID_TREE_CONSTR = 40032, ID_TREE_DEPS = 40033,
       ID_TREE_XMLSEL = 40034, ID_TREE_ERDIAG = 40035 };

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        createControls(hwnd);
        if (g_prefs.captureOutput)
            CheckMenuItem(GetMenu(hwnd), ID_TOGGLE_OUTPUT, MF_BYCOMMAND | MF_CHECKED);
        if (g_prefs.autoCommit)
            CheckMenuItem(GetMenu(hwnd), ID_AUTOCOMMIT, MF_BYCOMMAND | MF_CHECKED);
        applyTheme();
        return 0;
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORLISTBOX:
    case WM_CTLCOLORBTN: {
        HDC dc = (HDC)wp;
        SetTextColor(dc, g_theme.text);
        SetBkColor(dc, g_theme.ctlBg);
        return (LRESULT)(g_ctlBrush ? g_ctlBrush : (HBRUSH)(COLOR_WINDOW + 1));
    }
    case WM_ERASEBKGND: {
        RECT rc; GetClientRect(hwnd, &rc);
        FillRect((HDC)wp, &rc, g_winBrush ? g_winBrush : (HBRUSH)(COLOR_BTNFACE + 1));
        return 1;
    }
    case WM_SIZE:
        layout(hwnd);
        return 0;
    case WM_TIMER:
        if (wp == kBgTimerId) {                     // background job progress
            if (g_bgRunning.load()) {
                long long d = g_bgDone.load();
                std::string s = (g_bgKind == 1)
                    ? ("Importing:  " + std::to_string(d))
                    : ("Exporting -> " + g_bgFile + ":  " + std::to_string(d));
                if (g_bgTotal > 0) s += " / " + std::to_string(g_bgTotal);
                s += " row(s)   (right-click the grid to cancel)";
                SendMessageA(g_hStatus, SB_SETTEXTA, 0, (LPARAM)s.c_str());
            }
            return 0;
        }
        if (wp == 2) {
            KillTimer(hwnd, 2);
            char f[256] = {0};
            GetWindowTextA(g_hFilter, f, sizeof(f));
            refreshTree(f);
            return 0;
        }
        KillTimer(hwnd, 1);
        if (g_prefs.highlight || g_prefs.autoUpper) {
            int lc = (int)SendMessageA(g_hEdit, EM_GETLINECOUNT, 0, 0);
            int delta = lc - g_prevLineCount; if (delta < 0) delta = -delta;
            bool bigChange = (g_prevLineCount >= 0 && delta > 2);
            if (g_hlFull || bigChange) { applySyntax(g_hEdit); }   // scroll / paste / big edit
            else {                                                 // typing: only the edited line
                DWORD cs = 0, ce = 0; SendMessageA(g_hEdit, EM_GETSEL, (WPARAM)&cs, (LPARAM)&ce);
                int caretLine = (int)SendMessageA(g_hEdit, EM_EXLINEFROMCHAR, 0, (LPARAM)ce);
                applySyntax(g_hEdit, caretLine);
            }
            g_prevLineCount = lc;
        }
        g_hlFull = false;
        return 0;
    case WM_LBUTTONDOWN: {
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
        RECT rc; GetClientRect(hwnd, &rc);
        RECT sb; GetWindowRect(g_hStatus, &sb);
        int H = rc.bottom - (sb.bottom - sb.top);
        int belowY = kToolH + kTabH + 2, availH = H - belowY;
        int dy = belowY + (int)(availH * g_editRatio);     // horizontal divider y
        if (x >= g_treeW && x <= g_treeW + kGutter) {        // vertical divider
            g_dragV = true; SetCapture(hwnd); return 0;
        }
        if (g_prefs.dockConns && g_hConnList && x >= 0 && x < g_treeW &&
            y >= kToolH + g_connH && y <= kToolH + g_connH + kGutter) {
            g_dragC = true; SetCapture(hwnd); return 0;       // connections-panel divider
        }
        if (x > g_treeW + kGutter && y >= dy && y <= dy + kGutter) {
            g_dragH = true; SetCapture(hwnd); return 0;      // horizontal divider
        }
        if (g_prefs.captureOutput) {                          // results/output divider
            int editH = (int)(availH * g_editRatio);
            int listTop = belowY + editH + kGutter;
            int belowEditor = availH - editH - kGutter;
            int outH = g_outputH;
            if (outH > belowEditor - 60) outH = (belowEditor > 100) ? belowEditor - 60 : 0;
            int oy = listTop + (belowEditor - outH - kGutter);
            if (outH > 0 && x > g_treeW + kGutter && y >= oy && y <= oy + kGutter) {
                g_dragO = true; SetCapture(hwnd); return 0;
            }
        }
        break;
    }
    case WM_MOUSEMOVE: {
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
        RECT rc; GetClientRect(hwnd, &rc);
        RECT sb; GetWindowRect(g_hStatus, &sb);
        int H = rc.bottom - (sb.bottom - sb.top);
        int belowY = kToolH + kTabH + 2, availH = H - belowY;
        if (g_dragV) {
            g_treeW = x; layout(hwnd); return 0;
        }
        if (g_dragC) {
            g_connH = y - kToolH; layout(hwnd); return 0;
        }
        if (g_dragH) {
            if (availH > 0) g_editRatio = (double)(y - belowY) / availH;
            layout(hwnd); return 0;
        }
        if (g_dragO) {
            g_outputH = (belowY + availH) - y - kGutter;       // distance to bottom
            if (g_outputH < 40) g_outputH = 40;
            layout(hwnd); return 0;
        }
        // Hover cursor feedback over the gutters.
        int dy = belowY + (int)(availH * g_editRatio);
        if (x >= g_treeW && x <= g_treeW + kGutter)
            SetCursor(LoadCursor(nullptr, IDC_SIZEWE));
        else if (g_prefs.dockConns && g_hConnList && x >= 0 && x < g_treeW &&
                 y >= kToolH + g_connH && y <= kToolH + g_connH + kGutter)
            SetCursor(LoadCursor(nullptr, IDC_SIZENS));
        else if (x > g_treeW + kGutter && y >= dy && y <= dy + kGutter)
            SetCursor(LoadCursor(nullptr, IDC_SIZENS));
        else if (g_prefs.captureOutput) {
            int editH = (int)(availH * g_editRatio);
            int listTop = belowY + editH + kGutter;
            int belowEditor = availH - editH - kGutter;
            int outH = g_outputH;
            if (outH > belowEditor - 60) outH = (belowEditor > 100) ? belowEditor - 60 : 0;
            int oy = listTop + (belowEditor - outH - kGutter);
            if (outH > 0 && x > g_treeW + kGutter && y >= oy && y <= oy + kGutter)
                SetCursor(LoadCursor(nullptr, IDC_SIZENS));
        }
        break;
    }
    case WM_LBUTTONUP:
        if (g_dragV || g_dragH || g_dragO || g_dragC) { g_dragV = g_dragH = g_dragO = g_dragC = false; ReleaseCapture(); return 0; }
        break;
    case WM_DRAWITEM: {
        LPDRAWITEMSTRUCT d = (LPDRAWITEMSTRUCT)lp;
        if (d->CtlType == ODT_TAB) {
            char txt[128] = {0};
            TCITEMA ti; ZeroMemory(&ti, sizeof(ti));
            ti.mask = TCIF_TEXT; ti.pszText = txt; ti.cchTextMax = sizeof(txt);
            TabCtrl_GetItem(g_hTabs, d->itemID, &ti);
            bool sel = (d->itemState & ODS_SELECTED) != 0;
            RECT rc = d->rcItem;

            HBRUSH bg = CreateSolidBrush(sel ? g_theme.tabActive : g_theme.tabBg);
            FillRect(d->hDC, &rc, bg); DeleteObject(bg);
            if (sel) {                                  // accent bar on top
                RECT bar = { rc.left, rc.top, rc.right, rc.top + 3 };
                HBRUSH a = CreateSolidBrush(g_theme.accent);
                FillRect(d->hDC, &bar, a); DeleteObject(a);
            }
            SetBkMode(d->hDC, TRANSPARENT);
            SetTextColor(d->hDC, sel ? g_theme.text
                                     : (g_theme.dark ? RGB(150,150,150) : RGB(95, 100, 110)));
            HFONT of = (HFONT)SelectObject(d->hDC, g_hUI ? g_hUI : (HFONT)GetStockObject(DEFAULT_GUI_FONT));
            RECT tr = rc; tr.right -= 16;               // leave room for the X
            DrawTextA(d->hDC, txt, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            SelectObject(d->hDC, of);

            if (d->itemID < (UINT)g_tabs.size()) {      // real tab -> draw close X
                int cx = rc.right - 11, cy = (rc.top + rc.bottom) / 2;
                HPEN xp = CreatePen(PS_SOLID, 1, g_theme.dark ? RGB(170,170,170) : RGB(120,120,120));
                HPEN oxp = (HPEN)SelectObject(d->hDC, xp);
                MoveToEx(d->hDC, cx - 3, cy - 3, nullptr); LineTo(d->hDC, cx + 4, cy + 4);
                MoveToEx(d->hDC, cx + 3, cy - 3, nullptr); LineTo(d->hDC, cx - 4, cy + 4);
                SelectObject(d->hDC, oxp); DeleteObject(xp);
            }
            return TRUE;
        }
        break;
    }
    case WM_NOTIFY: {
        LPNMHDR nh = (LPNMHDR)lp;
        // Make tree category (root) nodes bold + accent-coloured so the schema
        // hierarchy stands out from the object leaves.
        if (nh->code == NM_CUSTOMDRAW && nh->hwndFrom == g_hTree) {
            LPNMTVCUSTOMDRAW cd = (LPNMTVCUSTOMDRAW)lp;
            if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
            if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
                HTREEITEM hi = (HTREEITEM)cd->nmcd.dwItemSpec;
                if (!TreeView_GetParent(g_hTree, hi)) {       // category node
                    if (g_hUIBold) SelectObject(cd->nmcd.hdc, g_hUIBold);
                    cd->clrText = RGB(35, 75, 140);
                    return CDRF_NEWFONT;
                }
                return CDRF_DODEFAULT;
            }
            return CDRF_DODEFAULT;
        }
        if (nh->code == TTN_GETDISPINFOA) {           // toolbar button tooltips
            NMTTDISPINFOA *di = (NMTTDISPINFOA *)lp;
            di->lpszText = (LPSTR)tooltipFor((int)nh->idFrom);
            di->hinst = nullptr;
            return 0;
        }
        if (nh->code == EN_SELCHANGE && nh->hwndFrom == g_hEdit) {
            updateCaretStatus();
            if (g_hGutter) InvalidateRect(g_hGutter, nullptr, FALSE);   // move the active-line marker
            return 0;
        }
        // Double-click a cell: behave per column type (image / binary / text).
        if (nh->code == NM_DBLCLK) {
            bool isList = false;
            for (auto *t : g_tabs) if (t->list == nh->hwndFrom) { isList = true; break; }
            if (isList) {
                LPNMITEMACTIVATE ia = (LPNMITEMACTIVATE)lp;
                if (ia->iItem >= 0 && ia->iSubItem >= 1) {
                    int col = ia->iSubItem - 1;
                    int kind = (col < (int)g_lastResult.colKind.size())
                               ? g_lastResult.colKind[col] : 0;
                    // identify the row + table for an exact-row update
                    std::string rowid = (ia->iItem < (int)g_lastResult.rowids.size())
                                        ? g_lastResult.rowids[ia->iItem] : "";
                    std::vector<std::string> tabs = collectTables(toUpper2(editorText()));
                    std::string table = tabs.empty() ? "" : tabs[0];
                    std::string colName = (col < (int)g_lastResult.columns.size())
                                          ? g_lastResult.columns[col] : "";
                    if (kind == 2) {                         // BLOB -> image / save / attach
                        long long key = (long long)ia->iItem * 100000 + (long long)col;
                        auto it = g_lastResult.blobCells.find(key);
                        std::string dlName = suggestedBlobName(ia->iItem);
                        if (it != g_lastResult.blobCells.end() && !it->second.empty()) {
                            if (!openImageViewer(it->second, table, colName, rowid, dlName)) {
                                if (MessageBoxA(hwnd,
                                    "This BLOB is not a recognizable image.\nSave it to a file?",
                                    "BLOB", MB_YESNO | MB_ICONQUESTION) == IDYES)
                                    saveBlobToFile(hwnd, it->second, dlName);
                            }
                        } else if (g_prefs.cellEdit) {
                            // NULL / empty BLOB: let the user attach a new image here.
                            attachBlobByRowid(hwnd, table, colName, rowid);
                        } else {
                            setStatus("Cell editing is off - enable it in Preferences.");
                        }
                    } else if (kind == 1) {                  // CLOB / XML text -> editor
                        if (ia->iItem < (int)g_lastResult.rows.size() &&
                            col < (int)g_lastResult.rows[ia->iItem].size()) {
                            std::string cur = g_lastResult.rows[ia->iItem][col];
                            if (cur == "(null)") cur.clear();   // edit a NULL as empty text
                            ClobCtx ctx{ table, colName, rowid, cur };
                            showClobEditor(hwnd, ctx);
                        }
                    } else {                                 // normal cell -> inline edit
                        if (!g_prefs.cellEdit) {
                            setStatus("Cell editing is off - enable it in Preferences.");
                        } else if (ia->iItem < (int)g_lastResult.rows.size() &&
                            col < (int)g_lastResult.rows[ia->iItem].size()) {
                            std::string cur = g_lastResult.rows[ia->iItem][col];
                            if (cur == "(null)") cur.clear();
                            beginCellEdit(nh->hwndFrom, ia->iItem, ia->iSubItem, col,
                                          table, colName, rowid, cur);
                        }
                    }
                }
                if (g_pendingRefresh) { g_pendingRefresh = false; refreshLastResult(); }
                return 0;
            }
        }
        // Alternating row colors on any results grid (the active tab's list).
        if (nh->code == NM_CUSTOMDRAW) {
            bool isList = false;
            for (auto *t : g_tabs) if (t->list == nh->hwndFrom) { isList = true; break; }
            if (isList) {
                LPNMLVCUSTOMDRAW cd = (LPNMLVCUSTOMDRAW)lp;
                switch (cd->nmcd.dwDrawStage) {
                    case CDDS_PREPAINT: return CDRF_NOTIFYITEMDRAW;
                    case CDDS_ITEMPREPAINT:
                        cd->clrText   = g_theme.gridText;
                        cd->clrTextBk = (cd->nmcd.dwItemSpec & 1)
                                        ? g_theme.gridAlt
                                        : g_theme.gridBg;
                        return CDRF_NOTIFYSUBITEMDRAW;   // need per-cell callbacks
                    case CDDS_ITEMPREPAINT | CDDS_SUBITEM: {
                        cd->clrText   = g_theme.gridText;
                        cd->clrTextBk = (cd->nmcd.dwItemSpec & 1)
                                        ? g_theme.gridAlt
                                        : g_theme.gridBg;
                        int dcol = (int)cd->iSubItem - 1;    // subitem 0 = hidden col
                        // Value-based tint (visual only): grey NULL/blank, red negatives.
                        if (dcol >= 0) {
                            char cell[80] = {0};
                            ListView_GetItemText(nh->hwndFrom, (int)cd->nmcd.dwItemSpec,
                                                 (int)cd->iSubItem, cell, (int)sizeof(cell));
                            if (cell[0] == '\0' ||
                                (cell[0] == '(' && (cell[1] == 'n' || cell[1] == 'N')))
                                cd->clrText = g_theme.dark ? RGB(135,135,135) : RGB(150,150,150);
                            else if (cell[0] == '-' && cell[1] >= '0' && cell[1] <= '9')
                                cd->clrText = g_theme.dark ? RGB(240,120,120) : RGB(198,40,40);
                        }
                        long long key = (long long)cd->nmcd.dwItemSpec * 100000 + dcol;
                        if (dcol >= 0 && g_hUIBold && g_dirtyCells.count(key))
                            SelectObject(cd->nmcd.hdc, g_hUIBold);   // edited cell -> bold
                        return CDRF_NEWFONT;
                    }
                }
                return CDRF_DODEFAULT;
            }
        }
        if (nh->hwndFrom == g_hTabs && nh->code == TCN_SELCHANGE) {
            int sel = TabCtrl_GetCurSel(g_hTabs);
            if (sel == (int)g_tabs.size()) addTab();   // the "+" item
            else switchTab(sel);
            return 0;
        }
        if (nh->hwndFrom == g_hTree && nh->code == NM_DBLCLK) {
            onTreeDblClk();
            return 0;
        }
        // Right-click an object in the browser -> context menu (Extract DDL).
        if (nh->hwndFrom == g_hTree && nh->code == NM_RCLICK) {
            POINT pt; GetCursorPos(&pt);
            POINT cpt = pt; ScreenToClient(g_hTree, &cpt);
            TVHITTESTINFO ht; ZeroMemory(&ht, sizeof(ht));
            ht.pt = cpt;
            HTREEITEM hit = TreeView_HitTest(g_hTree, &ht);
            if (hit && TreeView_GetParent(g_hTree, hit)) {   // object node only
                TreeView_SelectItem(g_hTree, hit);
                HMENU m = CreatePopupMenu();
                AppendMenuA(m, MF_STRING, ID_TREE_SELECT100, "Select first 100 rows");
                AppendMenuA(m, MF_STRING, ID_EXTRACT_DDL, "Extract DDL");
                AppendMenuA(m, MF_STRING, ID_DESCRIBE, "Describe");
                AppendMenuA(m, MF_SEPARATOR, 0, nullptr);
                AppendMenuA(m, MF_STRING, ID_TREE_INDEXES, "Indexes");
                AppendMenuA(m, MF_STRING, ID_TREE_CONSTR,  "Constraints");
                AppendMenuA(m, MF_STRING, ID_TREE_DEPS,    "Dependencies");
                AppendMenuA(m, MF_SEPARATOR, 0, nullptr);
                AppendMenuA(m, MF_STRING, ID_GEN_INSERT, "Generate INSERT");
                AppendMenuA(m, MF_STRING, ID_GEN_UPDATE, "Generate UPDATE");
                AppendMenuA(m, MF_STRING, ID_TREE_XMLSEL, "Generate XML-safe SELECT");
                AppendMenuA(m, MF_STRING, ID_TREE_ERDIAG, "ER diagram (this table + related)");
                AppendMenuA(m, MF_STRING, ID_INSERT_FORM, "Insert row (form)...");
                AppendMenuA(m, MF_SEPARATOR, 0, nullptr);
                AppendMenuA(m, MF_STRING, ID_TREE_COUNT, "Count rows");
                AppendMenuA(m, MF_STRING, ID_TREE_COPYNAME, "Copy name");
                TrackPopupMenu(m, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
                DestroyMenu(m);
            } else if (hit) {                                // category node -> Refresh
                HMENU m = CreatePopupMenu();
                AppendMenuA(m, MF_STRING, ID_REFRESH, "Refresh");
                TrackPopupMenu(m, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
                DestroyMenu(m);
            }
            return TRUE;
        }
        // Right-click the results grid -> Export to CSV.
        if (nh->hwndFrom == g_hList && nh->code == LVN_COLUMNCLICK) {
            NMLISTVIEW *nlv = (NMLISTVIEW *)lp;
            sortGridByColumn(nlv->iSubItem - 1);     // column 0 is the hidden helper column
            return 0;
        }
        if (nh->hwndFrom == g_hList && nh->code == LVN_ITEMCHANGED) {
            NMLISTVIEW *nlv = (NMLISTVIEW *)lp;
            if (nlv->uChanged & LVIF_STATE)          // selection/focus changed
                updateSelectionAggregate();
            return 0;
        }
        if (nh->hwndFrom == g_hList && nh->code == NM_RCLICK) {
            NMITEMACTIVATE *ia = (NMITEMACTIVATE *)lp;
            g_ctxRow = ia->iItem;
            g_ctxCol = ia->iSubItem - 1;             // data column behind the hidden col 0
            if (!g_lastResult.columns.empty()) {
                POINT pt; GetCursorPos(&pt);
                HMENU sub = CreatePopupMenu();
                AppendMenuA(sub, MF_STRING, ID_EXPORT_CSV,  "CSV (.csv)");
                AppendMenuA(sub, MF_STRING, ID_EXPORT_XLSX, "Spreadsheet (.xlsx)");
                AppendMenuA(sub, MF_STRING, ID_EXPORT_XLS,  "Spreadsheet (.xls)");
                AppendMenuA(sub, MF_STRING, ID_EXPORT_JSON, "JSON (.json)");
                AppendMenuA(sub, MF_STRING, ID_EXPORT_XML,  "XML (.xml)");
                AppendMenuA(sub, MF_STRING, ID_EXPORT_HTML, "HTML (.html)");
                AppendMenuA(sub, MF_SEPARATOR, 0, nullptr);
                AppendMenuA(sub, MF_STRING | (g_bgRunning.load() ? MF_GRAYED : 0),
                            ID_EXPORT_CSV_BG, "CSV in background (all rows)...");
                HMENU m = CreatePopupMenu();
                if (g_bgRunning.load()) {              // let the user stop a running export
                    AppendMenuA(m, MF_STRING, ID_BG_CANCEL, "Cancel background job");
                    AppendMenuA(m, MF_SEPARATOR, 0, nullptr);
                }
                AppendMenuA(m, MF_STRING, ID_COPY_CELL,   "Copy cell");
                AppendMenuA(m, MF_STRING, ID_COPY_CSV,    "Copy row(s) as CSV");
                AppendMenuA(m, MF_STRING, ID_COPY_INSERT, "Copy row(s) as INSERT");
                AppendMenuA(m, MF_STRING, ID_COUNT_ROWS,  "Count rows");
                AppendMenuA(m, MF_SEPARATOR, 0, nullptr);
                AppendMenuA(m, MF_POPUP, (UINT_PTR)sub, "Export to...");
                if (g_ctxCol >= 0) {            // column actions (need a real column)
                    AppendMenuA(m, MF_SEPARATOR, 0, nullptr);
                    AppendMenuA(m, MF_STRING, ID_COL_SORTA, "Sort ascending");
                    AppendMenuA(m, MF_STRING, ID_COL_SORTD, "Sort descending");
                    AppendMenuA(m, MF_STRING, ID_COL_LEFT,  "Move column left");
                    AppendMenuA(m, MF_STRING, ID_COL_RIGHT, "Move column right");
                    AppendMenuA(m, MF_STRING, ID_COL_STATS, "Column statistics...");
                }
                // Row editing (when allowed and the grid is a live single-table result)
                if (g_prefs.cellEdit && !currentSingleTable().empty() && gridHasRowids() && !currentIsView()) {
                    AppendMenuA(m, MF_SEPARATOR, 0, nullptr);
                    AppendMenuA(m, MF_STRING, ID_ROW_INSERT, "Insert row");
                    if (g_newRowActive)
                        AppendMenuA(m, MF_STRING, ID_ROW_SAVENEW, "Save new row");
                    AppendMenuA(m, MF_STRING, ID_ROW_DELETE, "Delete row");
                }
                TrackPopupMenu(m, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
                DestroyMenu(m);
            }
            return TRUE;
        }
        // Start an OLE drag of a result cell into the editor.
        if (nh->hwndFrom == g_hList && nh->code == LVN_BEGINDRAG) {
            NMLISTVIEW *nlv = (NMLISTVIEW *)lp;
            LVHITTESTINFO ht; ZeroMemory(&ht, sizeof(ht));
            ht.pt = nlv->ptAction;
            ListView_SubItemHitTest(g_hList, &ht);
            int sub = (ht.iSubItem >= 0) ? ht.iSubItem : 0;
            StartTextDrag(buildCellValue(nlv->iItem, sub));  // OLE drag loop
            return 0;
        }
        break;
    }
    case WM_INITMENUPOPUP:
        if ((HMENU)wp == g_hSnippetMenu) rebuildSnippetMenu();   // reflect new files on disk
        {   // BLOB insert only makes sense on an editable, single-table result
            bool canBlob = g_prefs.cellEdit && !currentSingleTable().empty()
                           && gridHasRowids() && !currentIsView();
            EnableMenuItem(GetMenu(hwnd), ID_BLOBIMG,
                           MF_BYCOMMAND | (canBlob ? MF_ENABLED : MF_GRAYED));
        }
        break;
    case WM_COMMAND:
        if (LOWORD(wp) >= ID_RECENT_BASE && LOWORD(wp) < ID_RECENT_BASE + kMaxRecent) {
            openRecent(LOWORD(wp) - ID_RECENT_BASE, hwnd);
            return 0;
        }
        if (LOWORD(wp) >= ID_SNIP_BASE && LOWORD(wp) < ID_SNIP_BASE + kMaxSnip) {
            insertSnippet(LOWORD(wp) - ID_SNIP_BASE);
            return 0;
        }
        if (LOWORD(wp) >= ID_BSNIP_BASE && LOWORD(wp) < ID_BSNIP_BASE + kBuiltinSnipCount) {
            insertBuiltinSnippet(LOWORD(wp) - ID_BSNIP_BASE);
            return 0;
        }
        if (LOWORD(wp) >= ID_CONN_BASE && LOWORD(wp) < ID_CONN_BASE + kMaxConns) {
            switchConnection(LOWORD(wp) - ID_CONN_BASE);
            return 0;
        }
        if (LOWORD(wp) == ID_SNIP_SAVE) { saveSnippet(hwnd); return 0; }
        if (LOWORD(wp) >= ID_CONNCLR_NONE && LOWORD(wp) <= ID_CONNCLR_PURPLE) {
            applyConnColor(LOWORD(wp)); savePrefs(); return 0;
        }
        if (LOWORD(wp) == IDC_CONNLIST &&
            (HIWORD(wp) == LBN_SELCHANGE || HIWORD(wp) == LBN_DBLCLK)) {
            int sel = (int)SendMessageA(g_hConnList, LB_GETCURSEL, 0, 0);
            if (sel >= 0) switchConnection(sel);
            return 0;
        }
        if (LOWORD(wp) == IDC_FILTER && HIWORD(wp) == EN_CHANGE) {
            SetTimer(hwnd, 2, 350, nullptr);   // debounce server-side filter
            return 0;
        }
        if (LOWORD(wp) == IDC_FILTERTYPE && HIWORD(wp) == CBN_SELCHANGE) {
            char f[256] = {0}; GetWindowTextA(g_hFilter, f, sizeof(f));
            refreshTree(f);                    // re-run search for the chosen type
            return 0;
        }
        if (HIWORD(wp) == EN_CHANGE && (HWND)lp == g_hEdit && !g_suppressChange) {
            markDirty();
            if (g_prefs.charCount) updateCharCount();
            if (g_prefs.highlight || g_prefs.autoUpper) {
                g_hlFull = false;                  // typing -> repaint only the edited line
                SetTimer(hwnd, 1, 250, nullptr);   // debounce highlight/upper
            }
            return 0;
        }
        switch (LOWORD(wp)) {
        case ID_CONNECT:    doConnect(hwnd); return 0;
        case ID_NEWCONN:    doNewConnection(hwnd); return 0;
        case ID_DISCONNECT:
            if (!confirmCloseUncommitted(hwnd)) return 0;   // user chose to stay
            g_db.disconnect();
            if (g_connSlots.size() > 1) {
                // Close this connection entirely and switch to another open one.
                ConnSlot *s = g_connSlots[g_activeSlot];
                delete s->db; delete s;
                g_connSlots.erase(g_connSlots.begin() + g_activeSlot);
                if (g_activeSlot >= (int)g_connSlots.size())
                    g_activeSlot = (int)g_connSlots.size() - 1;
                updateTitle();
                if (g_hFilter) SetWindowTextA(g_hFilter, "");
                if (g_db.isConnected()) refreshTree("");
                else TreeView_DeleteAllItems(g_hTree);
                rebuildConnMenu();
                setStatus(("Closed. Active connection: " + connSlotLabel(g_activeSlot)).c_str());
            } else {
                TreeView_DeleteAllItems(g_hTree);
                g_uncommitted = false;
                updateTitle();
                rebuildConnMenu();
                setStatus("Not connected");
            }
            return 0;
        case ID_EXECUTE:    doExecute(); return 0;
        case ID_EXECLINE:   doExecuteLine(); return 0;
        case ID_RUNTAB:     doRunWholeTab(); return 0;
        case ID_CASE_CYCLE: cycleCase(); return 0;
        case ID_GOTOLINE:   doGotoLine(); return 0;
        case ID_FIND:       doFind();     return 0;
        case ID_FINDNEXT:   doFindNext(); return 0;
        case ID_REPLACE:    doReplace();  return 0;
        case ID_EXPLAIN:    doExplainPlan(hwnd); return 0;
        case ID_FORMAT:     doFormat(); return 0;
        case ID_SHOWWS:
            g_prefs.showWhitespace = !g_prefs.showWhitespace;
            CheckMenuItem(GetMenu(hwnd), ID_SHOWWS,
                          g_prefs.showWhitespace ? MF_CHECKED : MF_UNCHECKED);
            if (g_hEdit) InvalidateRect(g_hEdit, nullptr, TRUE);
            savePrefs();
            return 0;
        case ID_MAX_EDITOR:   g_paneMode = (g_paneMode == 1) ? 0 : 1; layout(hwnd); return 0;
        case ID_MAX_RESULTS:  g_paneMode = (g_paneMode == 2) ? 0 : 2; layout(hwnd); return 0;
        case ID_RESTORE_PANES: g_paneMode = 0; layout(hwnd); return 0;
        case ID_EDIT_UNDO:   SetFocus(g_hEdit); SendMessageA(g_hEdit, EM_UNDO, 0, 0); return 0;
        case ID_EDIT_REDO:   SetFocus(g_hEdit); SendMessageA(g_hEdit, EM_REDO, 0, 0); return 0;
        case ID_EDIT_CUT:    SetFocus(g_hEdit); SendMessageA(g_hEdit, WM_CUT, 0, 0); return 0;
        case ID_EDIT_COPY:   SendMessageA(g_hEdit, WM_COPY, 0, 0); return 0;
        case ID_EDIT_PASTE:  SetFocus(g_hEdit); SendMessageA(g_hEdit, WM_PASTE, 0, 0); return 0;
        case ID_EDIT_SELALL: SetFocus(g_hEdit); SendMessageA(g_hEdit, EM_SETSEL, 0, -1); return 0;
        case ID_COL_INSERT:  SetFocus(g_hEdit); doColumnInsert(); return 0;
        case ID_PRINT:       printEditor(hwnd); return 0;
        case ID_ZOOM_IN:     g_prefs.editFontPx += 1; applyEditorFont(); if (g_prefs.charCount) updateCharCount(); return 0;
        case ID_ZOOM_OUT:    g_prefs.editFontPx -= 1; applyEditorFont(); if (g_prefs.charCount) updateCharCount(); return 0;
        case ID_ZOOM_RESET:  g_prefs.editFontPx = 15; applyEditorFont(); if (g_prefs.charCount) updateCharCount(); return 0;
        case ID_LINE_NUMBERS:
            g_prefs.showGutter = !g_prefs.showGutter; savePrefs();
            if (g_hMain) layout(g_hMain);
            CheckMenuItem(GetMenu(hwnd), ID_LINE_NUMBERS, MF_BYCOMMAND | (g_prefs.showGutter ? MF_CHECKED : MF_UNCHECKED));
            setStatus(g_prefs.showGutter ? "Line numbers on." : "Line numbers off.");
            return 0;
        case ID_WORDWRAP:
            g_prefs.wordWrap = !g_prefs.wordWrap; applyWordWrap();
            CheckMenuItem(GetMenu(hwnd), ID_WORDWRAP, MF_BYCOMMAND | (g_prefs.wordWrap ? MF_CHECKED : MF_UNCHECKED));
            setStatus(g_prefs.wordWrap ? "Word wrap on." : "Word wrap off.");
            return 0;
        case ID_CHARCOUNT:
            g_prefs.charCount = !g_prefs.charCount; layout(hwnd); updateCharCount();
            CheckMenuItem(GetMenu(hwnd), ID_CHARCOUNT, MF_BYCOMMAND | (g_prefs.charCount ? MF_CHECKED : MF_UNCHECKED));
            return 0;
        case ID_RUNSCRIPT:  doRunScript(); return 0;
        case ID_COMMIT:
            if (g_db.commit()) { g_uncommitted = false; updateTitle(); clearDirtyHighlights(); setStatus("Committed."); }
            else setStatus("Commit failed.");
            return 0;
        case ID_ROLLBACK:
            if (g_db.rollback()) {
                g_uncommitted = false; updateTitle();
                clearDirtyHighlights();
                refreshLastResult();              // revert the grid to the database state
                setStatus("Rolled back.");
            } else setStatus("Rollback failed.");
            return 0;
        case ID_NEWTAB:      addTab();        return 0;
        case ID_CLOSETAB:    closeActiveTab(); return 0;
        case ID_OPENFILE:    doOpenFile(hwnd); return 0;
        case ID_SAVEFILE:    doSaveTab(hwnd);  return 0;
        case ID_SAVEASFILE:  doSaveAs(hwnd);   return 0;
        case ID_SAVESHEET:   saveResultAsSheet(hwnd); return 0;
        case ID_MANAGESHEETS: manageSheets(hwnd);     return 0;
        case ID_GEN_INSERT:  doGenerateInsert(hwnd);  return 0;
        case ID_DYNSQL:      doDynSql(hwnd);          return 0;
        case ID_SCHEMA3D:    doSchema3D(hwnd);        return 0;
        case ID_GEN_UPDATE:  doGenerateUpdate(hwnd);  return 0;
        case ID_VLOOKUP:     doVlookup(hwnd);  return 0;
        case ID_PIVOT:       doPivot(hwnd);    return 0;
        case ID_COMPARE:     doCompare(hwnd);  return 0;
        case ID_HIERARCHY:   doHierarchy(hwnd); return 0;
        case ID_DATATOOLS:   doDataTools(hwnd); return 0;
        case ID_PREFS:       doPrefs(hwnd);   return 0;
        case ID_AUTOCOMMIT: {
            g_prefs.autoCommit = !g_prefs.autoCommit;
            g_db.setAutoCommit(g_prefs.autoCommit);
            savePrefs();
            CheckMenuItem(GetMenu(hwnd), ID_AUTOCOMMIT,
                          MF_BYCOMMAND | (g_prefs.autoCommit ? MF_CHECKED : MF_UNCHECKED));
            setStatus(g_prefs.autoCommit ? "Autocommit ON - changes save automatically."
                                         : "Autocommit OFF - use Commit to save.");
            return 0;
        }
        case ID_HELPFAQ:     showHelp(hwnd);        return 0;
        case ID_BLOBIMG:     showBlobInsert(hwnd);  return 0;
        case ID_CHART:       showChartDialog(hwnd); return 0;
        case ID_IMPORT_CSV:  doImportCsv(hwnd);     return 0;
        case ID_DESCRIBE: {
            // From the editor (F4): describe the object under the caret. From the
            // tree (right-click): describe the selected node (nameIn stays empty).
            std::string nm = (GetFocus() == g_hEdit) ? editorWordAtCaret() : std::string();
            doDescribe(hwnd, nm);
            return 0;
        }
        case ID_HISTORY:     showHistory(hwnd);    return 0;
        case ID_TPL_PROC:    newFromBuiltin(hwnd, "PROCEDURE"); return 0;
        case ID_TPL_FUNC:    newFromBuiltin(hwnd, "FUNCTION");  return 0;
        case ID_TPL_PKG:     newFromBuiltin(hwnd, "PACKAGE");   return 0;
        case ID_TPL_TABLE:   newFromBuiltin(hwnd, "TABLE");     return 0;
        case ID_TPL_VIEW:    newFromBuiltin(hwnd, "VIEW");      return 0;
        case ID_TPL_SEQ:     newFromBuiltin(hwnd, "SEQUENCE");  return 0;
        case ID_TPL_TRIG:    newFromBuiltin(hwnd, "TRIGGER");   return 0;
        case ID_TPL_SYN:     newFromBuiltin(hwnd, "SYNONYM");   return 0;
        case ID_TPL_OPEN:    doNewFromTemplate(hwnd); return 0;
        case ID_TPL_SAVE:    doSaveTemplate(hwnd);    return 0;
        case ID_TPL_MANAGE:  doManageTemplates(hwnd); return 0;
        case ID_ROW_INSERT:  doInsertRow();  return 0;
        case ID_COPY_CELL:   copyGridCell();   return 0;
        case ID_COL_LEFT:    moveGridColumn(g_ctxCol, -1); return 0;
        case ID_COL_RIGHT:   moveGridColumn(g_ctxCol, +1); return 0;
        case ID_COL_STATS:   showColumnStats(hwnd); return 0;
        case ID_MULTISORT:   showMultiSort(hwnd); return 0;
        case ID_HIST_TAB:    historyToTab(hwnd); return 0;
        case ID_GOAL:        showGoal(hwnd); return 0;
        case ID_QBUILD:      showQueryBuilder(hwnd); return 0;
        case ID_EXPLORER:    showExplorer(hwnd); return 0;
        case ID_COL_SORTA:   g_sortCol = -1; sortGridByColumn(g_ctxCol); return 0;             // force ascending
        case ID_COL_SORTD:   g_sortCol = g_ctxCol; g_sortAsc = true; sortGridByColumn(g_ctxCol); return 0; // force descending
        case ID_COPY_CSV:    copyGridCsv();    return 0;
        case ID_COPY_INSERT: copyGridInsert(); return 0;
        case ID_COUNT_ROWS:  countGridRows();  return 0;
        case ID_TREE_SELECT100: treeSelectTop100(); return 0;
        case ID_TREE_COPYNAME:  treeCopyName();     return 0;
        case ID_TREE_COUNT:     treeCountRows();     return 0;
        case ID_TREE_INDEXES:   treeShowIndexes();   return 0;
        case ID_TREE_CONSTR:    treeShowConstraints(); return 0;
        case ID_TREE_DEPS:      treeShowDeps();      return 0;
        case ID_TREE_XMLSEL:    treeGenXmlSelect();  return 0;
        case ID_TREE_ERDIAG:    doErDiagramTable();  return 0;
        case ID_RUNBINDS:       doRunWithBinds();    return 0;
        case ID_EXPLAIN_SQL:    doExplainSql(hwnd);  return 0;
        case ID_SESSIONS:       showActiveSessions(); return 0;
        case ID_LOCKS:          showLocks();         return 0;
        case ID_SCHEMA_COMPARE: doSchemaCompare();   return 0;
        case ID_ER_SCHEMA:      doErDiagramSchema(); return 0;
        case ID_ORACLE_PATH:    setOracleClientFolder(hwnd); return 0;
        case ID_INSERT_FORM:    doExpertInsert(hwnd, ""); return 0;
        case ID_ROW_SAVENEW: doSaveNewRow(); return 0;
        case ID_ROW_DELETE:  doDeleteRow();  return 0;
        case ID_REFRESH: {
            char f[256] = {0};
            GetWindowTextA(g_hFilter, f, sizeof(f));
            refreshTree(f);
            return 0;
        }
        case ID_TOGGLE_OUTPUT: {
            g_prefs.captureOutput = !g_prefs.captureOutput;
            savePrefs();
            if (g_prefs.captureOutput) enableDbmsOutput();
            syncMessagesPane();    // show/hide (floating or docked) to match the new state
            return 0;
        }
        case ID_MSGPANE_CLOSE:                 // 'X' on the docked Messages pane
            g_prefs.captureOutput = false;
            savePrefs();
            syncMessagesPane();                // hides the pane + unchecks the menu item
            SetFocus(g_hEdit);
            return 0;
        case ID_CONNPANE_CLOSE:                // 'X' on the docked Connections panel
            g_prefs.dockConns = false;
            savePrefs();
            if (g_hMain) layout(g_hMain);
            SetFocus(g_hEdit);
            return 0;
        case ID_CLEAR_OUTPUT:
            if (g_hOutput) SetWindowTextA(g_hOutput, "");
            setStatus("Messages pane cleared.");
            return 0;
        case ID_FLOAT_OUTPUT:
            toggleFloatOutput();
            g_prefs.floatMessages = g_outputFloating; savePrefs();
            CheckMenuItem(GetMenu(hwnd), ID_FLOAT_OUTPUT,
                          MF_BYCOMMAND | (g_outputFloating ? MF_CHECKED : MF_UNCHECKED));
            return 0;
        case ID_EXPORT_CSV:  exportCsv(hwnd);  return 0;
        case ID_EXPORT_CSV_BG: startBgExportCsv(hwnd); return 0;
        case ID_BG_CANCEL:   g_bgCancel.store(true); setStatus("Cancelling background job..."); return 0;
        case ID_EXPORT_XLS:  exportSpreadsheetXml(hwnd); return 0;
        case ID_EXPORT_XLSX: exportXlsx(hwnd);  return 0;
        case ID_EXPORT_JSON: exportJson(hwnd); return 0;
        case ID_EXPORT_XML:  exportXml(hwnd);  return 0;
        case ID_EXPORT_HTML: exportHtml(hwnd); return 0;        case ID_EXTRACT_DDL: doExtractDdl(hwnd); return 0;
        case ID_ABOUT:
            DialogBoxA((HINSTANCE)GetWindowLongPtr(hwnd, GWLP_HINSTANCE),
                       MAKEINTRESOURCEA(IDD_ABOUT), hwnd, AboutProc);
            return 0;
        case ID_EXIT:
            SendMessageA(hwnd, WM_CLOSE, 0, 0);   // share the uncommitted-changes prompt
            return 0;
        }
        return 0;
    case WM_BGEXPORT_DONE:
        KillTimer(hwnd, kBgTimerId);
        if (g_bgThread.joinable()) g_bgThread.join();     // full barrier before reading result
        setStatus(g_bgResultMsg.c_str());
        g_bgCancel.store(false);
        if (g_bgKind == 1) {                    // import: report tables created
            MessageBoxA(hwnd, g_bgResultMsg.c_str(), "Background import", MB_ICONINFORMATION);
        } else {                                // export: offer to open the folder
            bool failed = g_bgResultMsg.rfind("Background export failed", 0) == 0;
            std::string m = g_bgResultMsg + (failed ? "" : "\n\nOpen the containing folder?");
            int r = MessageBoxA(hwnd, m.c_str(), "Background export",
                                failed ? MB_ICONERROR : (MB_YESNO | MB_ICONINFORMATION));
            if (!failed && r == IDYES && !g_bgFile.empty()) {
                std::string sel = "/select,\"" + g_bgFile + "\"";
                ShellExecuteA(hwnd, "open", "explorer.exe", sel.c_str(), nullptr, SW_SHOWNORMAL);
            }
        }
        return 0;
    case WM_BGEXPORT_NEEDCOMMIT:
        KillTimer(hwnd, kBgTimerId);
        if (g_bgThread.joinable()) g_bgThread.join();
        if (g_uncommitted && g_db.isConnected()) {
            std::string q = "The background export couldn't read all rows:\n\n  " + g_bgResultMsg +
                            "\n\nThis usually means the table isn't committed yet, so a new session "
                            "can't see it.\n\n"
                            "Yes  = Commit your changes now and retry (exports ALL rows)\n"
                            "No   = Export just the visible rows\n"
                            "Cancel = Do nothing";
            int c = MessageBoxA(hwnd, q.c_str(), "Background export", MB_YESNOCANCEL | MB_ICONQUESTION);
            if (c == IDYES) {
                if (g_db.commit()) {                       // commit ONLY on the user's click
                    g_uncommitted = false; updateTitle(); clearDirtyHighlights();
                    setStatus("Committed; retrying background export (all rows)...");
                    bgLaunch(hwnd, true);                  // retry with the re-run
                } else {
                    setStatus("Commit failed; background export not retried.");
                }
            } else if (c == IDNO) {
                setStatus("Exporting the visible rows...");
                bgLaunch(hwnd, false);                     // export the grid snapshot only
            } else {
                setStatus("Background export cancelled.");
            }
        } else {
            std::string q = "The background export couldn't read all rows:\n\n  " + g_bgResultMsg +
                            "\n\nThe object isn't visible to a new session. Export just the visible rows?";
            if (MessageBoxA(hwnd, q.c_str(), "Background export", MB_YESNO | MB_ICONWARNING) == IDYES)
                bgLaunch(hwnd, false);
            else
                setStatus("Background export cancelled.");
        }
        return 0;
    case WM_CLOSE:
        if (g_bgRunning.load()) {                          // stop a running export cleanly
            g_bgCancel.store(true);
            if (g_bgThread.joinable()) g_bgThread.join();
        }
        if (!confirmSaveAllTabs(hwnd)) return 0;           // unsaved query tabs
        if (!confirmCloseAllUncommitted(hwnd)) return 0;   // uncommitted DB changes
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY: {
        WINDOWPLACEMENT wpl; wpl.length = sizeof(wpl);
        if (GetWindowPlacement(hwnd, &wpl)) {
            g_prefs.winMax = (wpl.showCmd == SW_SHOWMAXIMIZED);
            RECT &nr = wpl.rcNormalPosition;     // normal (un-maximized) rect
            g_prefs.winX = nr.left;  g_prefs.winY = nr.top;
            g_prefs.winW = nr.right - nr.left;  g_prefs.winH = nr.bottom - nr.top;
        }
        g_prefs.saveTreeW = g_treeW;
        g_prefs.saveOutputH = g_outputH;
        g_prefs.saveConnH = g_connH;
        g_prefs.saveEditRatio = g_editRatio;
        savePrefs();
        if (g_hMono) DeleteObject(g_hMono);
        PostQuitMessage(0);
        return 0;
    }
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int nShow)
{
    INITCOMMONCONTROLSEX icc;
    icc.dwSize = sizeof(icc);
    icc.dwICC  = ICC_TREEVIEW_CLASSES | ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES | ICC_TAB_CLASSES | ICC_DATE_CLASSES;
    InitCommonControlsEx(&icc);

    OleInitialize(nullptr);          // required for OLE drag-and-drop
    LoadLibraryA("Riched20.dll");    // registers the RichEdit20A window class
    Gdiplus::GdiplusStartupInput gdipIn;
    Gdiplus::GdiplusStartup(&g_gdiplusToken, &gdipIn, nullptr);

    initConnectionDefaults();
    loadPrefs();
    if (g_prefs.editFontPx < 8 || g_prefs.editFontPx > 48) g_prefs.editFontPx = 15;
    if (g_prefs.saveTreeW   > 0)    g_treeW     = g_prefs.saveTreeW;     // restore splitters
    if (g_prefs.saveOutputH > 0)    g_outputH   = g_prefs.saveOutputH;
    if (g_prefs.saveConnH   > 0)    g_connH     = g_prefs.saveConnH;
    if (g_prefs.saveEditRatio > 0.0) g_editRatio = g_prefs.saveEditRatio;
    loadSheetsFromDisk();            // restore sheets saved in the workspace

    WNDCLASSA wc; ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
    wc.hIcon         = LoadIconA(hInst, MAKEINTRESOURCEA(IDI_APPICON));
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = kClassName;
    wc.lpszMenuName  = MAKEINTRESOURCEA(IDR_MENU);
    RegisterClassA(&wc);

    // Restore the remembered window placement when it is sane and on-screen.
    int wx = CW_USEDEFAULT, wy = CW_USEDEFAULT, ww = 1000, wh = 680;
    if (g_prefs.winW > 200 && g_prefs.winH > 150) {
        int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
        int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
        int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (g_prefs.winX > vx - g_prefs.winW + 80 && g_prefs.winX < vx + vw - 80 &&
            g_prefs.winY > vy - 40 && g_prefs.winY < vy + vh - 40) {
            wx = g_prefs.winX; wy = g_prefs.winY; ww = g_prefs.winW; wh = g_prefs.winH;
        }
    }
    g_hMain = CreateWindowExA(0, kClassName, "DPSQLStudio v0.1.0 (Beta)",
        WS_OVERLAPPEDWINDOW, wx, wy, ww, wh,
        nullptr, nullptr, hInst, nullptr);
    ShowWindow(g_hMain, g_prefs.winMax ? SW_SHOWMAXIMIZED : nShow);
    UpdateWindow(g_hMain);
    updateTitle();                               // seed the connection status pane
    captureRecentMenu(g_hMain);                  // wire up the Recent Files submenu
    captureSnippetMenu(g_hMain);                 // wire up the Snippets submenu
    captureConnMenu(g_hMain);                    // wire up the Connections menu
    CheckMenuItem(GetMenu(g_hMain), ID_SHOWWS,
                  g_prefs.showWhitespace ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(GetMenu(g_hMain), ID_WORDWRAP,
                  g_prefs.wordWrap ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(GetMenu(g_hMain), ID_CHARCOUNT,
                  g_prefs.charCount ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(GetMenu(g_hMain), ID_LINE_NUMBERS,
                  g_prefs.showGutter ? MF_CHECKED : MF_UNCHECKED);
    applyWordWrap();                              // also re-lays out (positions char bar)
    updateCharCount();
    applyConnColor(g_prefs.connColorId);         // restore connection tint
    g_dlgHook = SetWindowsHookExA(WH_CBT, DlgCbtProc, nullptr, GetCurrentThreadId());
    g_prefs.floatMessages = false;               // always start docked - floating is a per-session
                                                 // choice, so no empty Messages window pops up at launch
    CheckMenuItem(GetMenu(g_hMain), ID_FLOAT_OUTPUT, MF_BYCOMMAND | MF_UNCHECKED);
    CheckMenuItem(GetMenu(g_hMain), ID_TOGGLE_OUTPUT,
                  MF_BYCOMMAND | (g_prefs.captureOutput ? MF_CHECKED : MF_UNCHECKED));

    HACCEL accel = LoadAcceleratorsA(hInst, MAKEINTRESOURCEA(IDR_ACCEL));
    MSG msg;
    while (GetMessage(&msg, nullptr, 0, 0) > 0) {
        if (!TranslateAcceleratorA(g_hMain, accel, &msg)) {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }
    }
    if (g_gdiplusToken) Gdiplus::GdiplusShutdown(g_gdiplusToken);
    OleUninitialize();
    return (int)msg.wParam;
}
