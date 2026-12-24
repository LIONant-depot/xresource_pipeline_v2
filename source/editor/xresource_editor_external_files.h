#ifndef XRESOURCE_EDITOR_EXTERNAL_FILES_H
#define XRESOURCE_EDITOR_EXTERNAL_FILES_H
#pragma once
//
// Files dragged INTO the editor from outside it (Windows Explorer, a desktop, another program). The way out is xresource_editor_asset_ole_drag.h.
//
// Windows tells a window what is held over it through an IDropTarget. Every window of the editor gets one (an undocked panel is a window of its own), and what it
// hears is passed on as the editor's own: the place as ImGui's mouse position, the files as an ImGui drag from an external source. So whoever wants files takes them as
// it takes any other drag, inside its BeginDragDropTarget():
//
//      if (const auto* pFiles = xresource_editor::external_files::AcceptDrop()) ...      // absolute paths, files and folders
//
// and Windows shows "copy" over a place that takes them and "no" over one that does not. The files are not in the project yet: PlaceFor() says where one can go.
//
#include "imgui.h"
#include "imgui_internal.h"     // ClearDragDrop, and who accepted the drag last
#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <span>
#include <string>
#include <vector>
#if defined(_WIN32)
    #include <windows.h>
    #include <ole2.h>
    #include <shlobj.h>
    #include <shellapi.h>
    #include <atomic>
#endif

namespace xresource_editor::external_files
{
    inline constexpr const char* s_pPayload = "XRESOURCE_EDITOR_EXTERNAL_FILES";

    enum class phase : unsigned char { NONE, OVER, LEFT, DROPPED };
    struct held
    {
        std::vector<std::wstring> m_Files;                      // absolute; kept until the next drag, so whoever takes a drop can read them
        phase                     m_Phase  = phase::NONE;
        bool                      m_bTaken = false;             // the place under the mouse takes them
    };
    inline held g_Held;

    inline void Enter(std::vector<std::wstring> Files) noexcept { g_Held = { std::move(Files), phase::OVER, false }; }
    inline void Leave() noexcept { if (g_Held.m_Phase == phase::OVER) g_Held.m_Phase = phase::LEFT; }
    inline void Drop()  noexcept { if (g_Held.m_Phase == phase::OVER) g_Held.m_Phase = g_Held.m_bTaken ? phase::DROPPED : phase::LEFT; }

    // Inside BeginDragDropTarget(): the files, when they are dropped here
    inline const std::vector<std::wstring>* AcceptDrop() noexcept { return ImGui::AcceptDragDropPayload(s_pPayload) ? &g_Held.m_Files : nullptr; }
    // What is held over the editor now, for a place that takes only some kinds: null when nothing is
    inline const std::vector<std::wstring>* Held() noexcept { return g_Held.m_Phase == phase::OVER || g_Held.m_Phase == phase::DROPPED ? &g_Held.m_Files : nullptr; }

    //------------------------------------------------------------------------------------------------

    inline bool SameFile(const std::filesystem::path& A, const std::filesystem::path& B) noexcept
    {
        std::error_code Ec; if (std::filesystem::equivalent(A, B, Ec)) return true;
        if (!std::filesystem::is_regular_file(A, Ec) || !std::filesystem::is_regular_file(B, Ec) || std::filesystem::file_size(A, Ec) != std::filesystem::file_size(B, Ec)) return false;
        std::ifstream Fa(A, std::ios::binary), Fb(B, std::ios::binary); std::vector<char> Ba(1 << 16), Bb(1 << 16);
        while (Fa && Fb)
        {
            Fa.read(Ba.data(), std::streamsize(Ba.size())); Fb.read(Bb.data(), std::streamsize(Bb.size()));
            if (Fa.gcount() != Fb.gcount() || !std::equal(Ba.begin(), Ba.begin() + Fa.gcount(), Bb.begin())) return false;
        }
        return Fa.eof() && Fb.eof();
    }

    // Where a file or folder from outside goes in Folder: under its own name, or "name (2)" when another one has it. bHad: it is there already, the same (nothing to copy)
    // Promised: the places given to others of the same drag that are not copied yet (a search result can hold two files of one name)
    inline std::filesystem::path PlaceFor(const std::filesystem::path& From, const std::filesystem::path& Folder, bool& bHad, std::span<const std::filesystem::path> Promised = {}) noexcept
    {
        const auto isPromised = [&](const std::filesystem::path& P) { return std::ranges::any_of(Promised, [&](const auto& O) { return std::ranges::equal(O.wstring(), P.wstring(), [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); }); }); };
        std::error_code Ec; const bool bDir = std::filesystem::is_directory(From, Ec); auto To = Folder / From.filename(); bHad = false;
        for (int i = 2; isPromised(To) || std::filesystem::exists(To, Ec); ++i)
        {
            if (!isPromised(To) && (bHad = SameFile(From, To))) return To;
            To = Folder / (bDir ? std::format(L"{} ({})", From.filename().wstring(), i) : std::format(L"{} ({}){}", From.stem().wstring(), i, From.extension().wstring()));
        }
        return To;
    }

    //------------------------------------------------------------------------------------------------

#if defined(_WIN32)
    // What Windows calls while something is held over one of the editor's windows, from inside the message loop of the thread that made the window
    struct drop_target : IDropTarget
    {
        std::atomic<ULONG>  m_Ref{ 1 };
        HWND                m_hWnd    = nullptr;
        IDropTargetHelper*  m_pHelper = nullptr;        // draws the picture of what is held, as Explorer does

        explicit drop_target(HWND hWnd) noexcept : m_hWnd(hWnd) { (void)::CoCreateInstance(CLSID_DragDropHelper, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m_pHelper)); }
        virtual ~drop_target() { if (m_pHelper) m_pHelper->Release(); }

        HRESULT __stdcall QueryInterface(REFIID riid, void** ppv) noexcept override
        {
            if (riid == IID_IUnknown || riid == IID_IDropTarget) { *ppv = this; AddRef(); return S_OK; }
            *ppv = nullptr; return E_NOINTERFACE;
        }
        ULONG __stdcall AddRef() noexcept override { return ++m_Ref; }
        ULONG __stdcall Release() noexcept override { const ULONG N = --m_Ref; if (N == 0) delete this; return N; }

        static std::vector<std::wstring> Files(IDataObject* pData) noexcept
        {
            std::vector<std::wstring> Out; FORMATETC F{ CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL }; STGMEDIUM M{};
            if (!pData || FAILED(pData->GetData(&F, &M))) return Out;
            if (auto hDrop = static_cast<HDROP>(::GlobalLock(M.hGlobal)))
            {
                const UINT n = ::DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
                for (UINT i = 0; i < n; ++i) { std::wstring S(::DragQueryFileW(hDrop, i, nullptr, 0) + 1, L'\0'); S.resize(::DragQueryFileW(hDrop, i, S.data(), UINT(S.size()))); if (!S.empty()) Out.push_back(std::move(S)); }
                ::GlobalUnlock(M.hGlobal);
            }
            ::ReleaseStgMedium(&M); return Out;
        }
        // No mouse message comes while another program holds the drag: the interface is told from here where the mouse is. (Not by a WM_MOUSEMOVE of our own: the window then asks to
        // be told when the mouse leaves, and with the mouse held by another program Windows says at once that it has.)
        void Move(POINTL P) noexcept
        {
            if (!ImGui::GetCurrentContext()) return;
            auto& io = ImGui::GetIO(); POINT C{ P.x, P.y }; if (!(io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable)) ::ScreenToClient(m_hWnd, &C);
            io.AddMousePosEvent(float(C.x), float(C.y));
        }
        static DWORD Effect(DWORD Allowed) noexcept { return g_Held.m_bTaken && (Allowed & DROPEFFECT_COPY) ? DROPEFFECT_COPY : DROPEFFECT_NONE; }      // (a copy always: the files outside stay where they are)

        HRESULT __stdcall DragEnter(IDataObject* pData, DWORD, POINTL P, DWORD* pEffect) noexcept override
        {
            if (auto F = Files(pData); !F.empty()) Enter(std::move(F));
            ::SendMessageW(m_hWnd, WM_MOUSELEAVE, 0, 0); Move(P); *pEffect = Effect(*pEffect); if (m_pHelper) { POINT S{ P.x, P.y }; m_pHelper->DragEnter(m_hWnd, pData, &S, *pEffect); }
            return S_OK;
        }
        HRESULT __stdcall DragOver(DWORD, POINTL P, DWORD* pEffect) noexcept override
        {
            Move(P); *pEffect = Effect(*pEffect); if (m_pHelper) { POINT S{ P.x, P.y }; m_pHelper->DragOver(&S, *pEffect); }
            return S_OK;
        }
        HRESULT __stdcall DragLeave() noexcept override
        {
            Leave(); if (ImGui::GetCurrentContext()) ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX); if (m_pHelper) m_pHelper->DragLeave();
            return S_OK;
        }
        HRESULT __stdcall Drop(IDataObject* pData, DWORD, POINTL P, DWORD* pEffect) noexcept override
        {
            *pEffect = Effect(*pEffect); external_files::Drop(); if (m_pHelper) { POINT S{ P.x, P.y }; m_pHelper->Drop(pData, &S, *pEffect); }
            ::SetForegroundWindow(m_hWnd); return S_OK;
        }
    };

    // The editor's windows as they are now: a new one is told to listen (a window that goes takes its registration's mark with it)
    inline void Listen(std::span<const HWND> Windows) noexcept
    {
        static const bool s_bOle = SUCCEEDED(::OleInitialize(nullptr)); if (!s_bOle) return;
        for (const HWND h : Windows) if (h && !::GetPropW(h, L"xresource.external_files"))
        {
            auto* p = new drop_target(h); (void)::RegisterDragDrop(h, p); p->Release(); ::SetPropW(h, L"xresource.external_files", reinterpret_cast<HANDLE>(1));
        }
    }
#endif

    // Once a frame, right after the interface's frame has begun
    inline void Frame() noexcept
    {
        auto& g = *ImGui::GetCurrentContext(); const bool bOurs = g.DragDropActive && g.DragDropPayload.IsDataType(s_pPayload);
        g_Held.m_bTaken = bOurs && g.DragDropAcceptIdPrev != 0;
        if (g_Held.m_Phase == phase::OVER)
        {
            if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceExtern | ImGuiDragDropFlags_SourceNoPreviewTooltip)) { const int n = int(g_Held.m_Files.size()); ImGui::SetDragDropPayload(s_pPayload, &n, sizeof(n)); ImGui::EndDragDropSource(); }
        }
        else if (g_Held.m_Phase == phase::LEFT) { if (bOurs) ImGui::ClearDragDrop(); g_Held.m_Phase = phase::NONE; }
        else if (g_Held.m_Phase == phase::DROPPED && !bOurs) g_Held.m_Phase = phase::NONE;      // (not offered any more: ImGui gives it this frame to the place that took it in the last one)
    }
}

#endif
