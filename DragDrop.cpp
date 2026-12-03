//
// DragDrop.cpp - OLE drag-and-drop, written fresh from the standard Windows
// pattern (IDropSource / IDataObject / IDropTarget). No MFC.
//
//   * StartTextDrag(text)  - call when a grid cell/header drag begins; runs a
//     real OLE drag loop carrying the given text as CF_TEXT.
//   * RegisterEditorDropTarget(hEdit) - makes the editor accept the drop and
//     insert the text at the nearest character under the mouse.
//
#include <windows.h>
#include <ole2.h>
#include <shlobj.h>
#include <string>

// ----------------------------------------------------------------------------
// A minimal IDataObject that carries a single CF_TEXT string.
// ----------------------------------------------------------------------------
class TextDataObject : public IDataObject {
public:
    explicit TextDataObject(const std::string &text) : m_ref(1), m_text(text) {}

    // --- IUnknown ---
    STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override {
        if (riid == IID_IUnknown || riid == IID_IDataObject) {
            *ppv = static_cast<IDataObject *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++m_ref; }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = --m_ref;
        if (r == 0) delete this;
        return r;
    }

    // --- IDataObject ---
    STDMETHODIMP GetData(FORMATETC *fe, STGMEDIUM *stg) override {
        if (fe->cfFormat != CF_TEXT || !(fe->tymed & TYMED_HGLOBAL))
            return DV_E_FORMATETC;
        size_t n = m_text.size() + 1;
        HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, n);
        if (!h) return E_OUTOFMEMORY;
        void *p = GlobalLock(h);
        if (!p) { GlobalFree(h); return E_OUTOFMEMORY; }
        memcpy(p, m_text.c_str(), n);
        GlobalUnlock(h);
        stg->tymed = TYMED_HGLOBAL;
        stg->hGlobal = h;
        stg->pUnkForRelease = nullptr;
        return S_OK;
    }
    STDMETHODIMP GetDataHere(FORMATETC *, STGMEDIUM *) override { return E_NOTIMPL; }
    STDMETHODIMP QueryGetData(FORMATETC *fe) override {
        return (fe->cfFormat == CF_TEXT && (fe->tymed & TYMED_HGLOBAL))
                   ? S_OK : DV_E_FORMATETC;
    }
    STDMETHODIMP GetCanonicalFormatEtc(FORMATETC *, FORMATETC *fout) override {
        fout->ptd = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP SetData(FORMATETC *, STGMEDIUM *, BOOL) override { return E_NOTIMPL; }
    STDMETHODIMP EnumFormatEtc(DWORD dir, IEnumFORMATETC **ppEnum) override {
        if (dir == DATADIR_GET)
            return SHCreateStdEnumFmtEtc(1, &m_fmt, ppEnum);
        return E_NOTIMPL;
    }
    STDMETHODIMP DAdvise(FORMATETC *, DWORD, IAdviseSink *, DWORD *) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    STDMETHODIMP DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    STDMETHODIMP EnumDAdvise(IEnumSTATDATA **) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }

private:
    ULONG       m_ref;
    std::string m_text;
    FORMATETC   m_fmt = { CF_TEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
};

// ----------------------------------------------------------------------------
// A minimal IDropSource: keep dragging while the left button is held.
// ----------------------------------------------------------------------------
class TextDropSource : public IDropSource {
public:
    TextDropSource() : m_ref(1) {}
    STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override {
        if (riid == IID_IUnknown || riid == IID_IDropSource) {
            *ppv = static_cast<IDropSource *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++m_ref; }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = --m_ref;
        if (r == 0) delete this;
        return r;
    }
    STDMETHODIMP QueryContinueDrag(BOOL esc, DWORD keyState) override {
        if (esc) return DRAGDROP_S_CANCEL;
        if (!(keyState & MK_LBUTTON)) return DRAGDROP_S_DROP;  // released -> drop
        return S_OK;
    }
    STDMETHODIMP GiveFeedback(DWORD) override {
        return DRAGDROP_S_USEDEFAULTCURSORS;  // standard drag cursors
    }
private:
    ULONG m_ref;
};

// ----------------------------------------------------------------------------
// The editor's drop target: on drop, pull CF_TEXT and insert at the nearest
// character under the mouse.
// ----------------------------------------------------------------------------
class EditorDropTarget : public IDropTarget {
public:
    explicit EditorDropTarget(HWND hEdit) : m_ref(1), m_hEdit(hEdit) {}

    STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override {
        if (riid == IID_IUnknown || riid == IID_IDropTarget) {
            *ppv = static_cast<IDropTarget *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++m_ref; }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = --m_ref;
        if (r == 0) delete this;
        return r;
    }

    STDMETHODIMP DragEnter(IDataObject *pdo, DWORD, POINTL pt, DWORD *eff) override {
        m_canDrop = hasText(pdo);
        moveCaret(pt);
        *eff = m_canDrop ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return S_OK;
    }
    STDMETHODIMP DragOver(DWORD, POINTL pt, DWORD *eff) override {
        moveCaret(pt);
        *eff = m_canDrop ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return S_OK;
    }
    STDMETHODIMP DragLeave() override { return S_OK; }
    STDMETHODIMP Drop(IDataObject *pdo, DWORD, POINTL pt, DWORD *eff) override {
        *eff = DROPEFFECT_NONE;
        FORMATETC fe = { CF_TEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
        STGMEDIUM stg;
        if (SUCCEEDED(pdo->GetData(&fe, &stg))) {
            char *p = (char *)GlobalLock(stg.hGlobal);
            if (p) {
                insertAtPoint(pt, p);          // place EXACTLY where released
                GlobalUnlock(stg.hGlobal);
                *eff = DROPEFFECT_COPY;
            }
            ReleaseStgMedium(&stg);
        }
        return S_OK;
    }

private:
    bool hasText(IDataObject *pdo) {
        FORMATETC fe = { CF_TEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
        return pdo->QueryGetData(&fe) == S_OK;
    }

    // Live caret feedback while dragging (nearest character).
    void moveCaret(POINTL ptScreen) {
        POINT p = { ptScreen.x, ptScreen.y };
        ScreenToClient(m_hEdit, &p);
        POINTL pl = { p.x, p.y };
        LRESULT ci = SendMessageA(m_hEdit, EM_CHARFROMPOS, 0, (LPARAM)&pl);
        if (ci < 0) ci = GetWindowTextLengthA(m_hEdit);
        SendMessageA(m_hEdit, EM_SETSEL, ci, ci);
    }

    // Insert 'text' at the exact pixel point where the mouse was released.
    // If that point is past the end of a line or below the last line, pad with
    // spaces / line-breaks so the text appears right there.
    void insertAtPoint(POINTL ptScreen, const char *text) {
        POINT p = { ptScreen.x, ptScreen.y };
        ScreenToClient(m_hEdit, &p);

        // Font metrics (line height + average character width).
        HDC dc = GetDC(m_hEdit);
        HFONT f = (HFONT)SendMessageA(m_hEdit, WM_GETFONT, 0, 0);
        HFONT of = f ? (HFONT)SelectObject(dc, f) : nullptr;
        TEXTMETRICA tm; GetTextMetricsA(dc, &tm);
        if (of) SelectObject(dc, of);
        ReleaseDC(m_hEdit, dc);
        int lineH = tm.tmHeight       > 0 ? tm.tmHeight       : 16;
        int charW = tm.tmAveCharWidth > 0 ? tm.tmAveCharWidth : 8;

        int textLen = GetWindowTextLengthA(m_hEdit);

        // Pixel position of the end of the existing text.
        POINTL endPt = { 0, 0 };
        SendMessageA(m_hEdit, EM_POSFROMCHAR, (WPARAM)&endPt, (LPARAM)textLen);

        std::string pad;
        int insertPos;

        if (p.y > endPt.y + lineH / 2) {
            // Released BELOW the last line: add line breaks, then spaces.
            int rows = (p.y - endPt.y) / lineH;
            if (rows < 1) rows = 1;
            for (int i = 0; i < rows; ++i) pad += "\r\n";
            int cols = p.x / charW;
            for (int i = 0; i < cols; ++i) pad += ' ';
            insertPos = textLen;
        } else {
            // Released on an existing line: nearest char, pad spaces if to the
            // right of that line's text.
            POINTL pl = { p.x, p.y };
            LRESULT ci = SendMessageA(m_hEdit, EM_CHARFROMPOS, 0, (LPARAM)&pl);
            insertPos = (ci < 0) ? textLen : (int)ci;
            POINTL cp = { 0, 0 };
            SendMessageA(m_hEdit, EM_POSFROMCHAR, (WPARAM)&cp, (LPARAM)insertPos);
            int cols = (p.x - cp.x) / charW;
            for (int i = 0; i < cols; ++i) pad += ' ';
        }

        std::string ins = pad + text;
        SetFocus(m_hEdit);
        SendMessageA(m_hEdit, EM_SETSEL, insertPos, insertPos);
        SendMessageA(m_hEdit, EM_REPLACESEL, TRUE, (LPARAM)ins.c_str());
    }

    ULONG m_ref;
    HWND  m_hEdit;
    bool  m_canDrop = false;
};

// ----------------------------------------------------------------------------
// Public entry points used by main.cpp
// ----------------------------------------------------------------------------
extern "C" void StartTextDrag(const std::string &text)
{
    TextDataObject *data = new TextDataObject(text);
    TextDropSource *src  = new TextDropSource();
    DWORD effect = 0;
    DoDragDrop(data, src, DROPEFFECT_COPY, &effect);  // blocks until dropped
    data->Release();
    src->Release();
}

extern "C" bool RegisterEditorDropTarget(HWND hEdit)
{
    // RichEdit registers its own drop target; revoke it so OUR position-aware
    // target handles the drop (landing the text where the mouse is released).
    RevokeDragDrop(hEdit);
    EditorDropTarget *t = new EditorDropTarget(hEdit);
    HRESULT hr = RegisterDragDrop(hEdit, t);
    t->Release();   // RegisterDragDrop holds its own reference
    return SUCCEEDED(hr);
}
