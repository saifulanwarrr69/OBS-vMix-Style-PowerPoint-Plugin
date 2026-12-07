#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/platform.h>

#include <QDockWidget>
#include <QListWidget>
#include <QPushButton>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QMainWindow>
#include <QIcon>
#include <QPixmap>
#include <QImage>
#include <QImageReader>
#include <QApplication>
#include <QKeyEvent>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <oleauto.h>
#include <string>
#include <vector>
#include <filesystem>
#include <algorithm>
#include <thread>
#include <atomic>
#include <fstream>
#include <mutex>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-vmix-ppt", "en-US")

namespace fs = std::filesystem;

struct ppt_source_data;
static ppt_source_data* g_activeSource = nullptr;
static std::vector<ppt_source_data*> g_allSources;
static std::mutex g_sourcesMtx;
static HHOOK g_keyboardHook = NULL;
static bool g_pointerEnabled = true;
static std::atomic<bool> g_watcherRunning{false};
static std::thread g_watcherThread;
static std::atomic<uint64_t> g_loadGeneration{0};
static std::atomic<uint64_t> g_lastNavTick{0};

void ppt_next_slide();
void ppt_prev_slide();
void ppt_reload_current();

static void TriggerDebounceNav(bool isNext) {
    uint64_t now = GetTickCount64();
    uint64_t prev = g_lastNavTick.load();
    if (now - prev < 90) return;
    g_lastNavTick.store(now);
    if (isNext) {
        QMetaObject::invokeMethod(qApp, []() { ppt_next_slide(); }, Qt::QueuedConnection);
    } else {
        QMetaObject::invokeMethod(qApp, []() { ppt_prev_slide(); }, Qt::QueuedConnection);
    }
}

LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && g_pointerEnabled && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
        KBDLLHOOKSTRUCT* pKey = (KBDLLHOOKSTRUCT*)lParam;
        if (pKey->vkCode == VK_NEXT || pKey->vkCode == VK_RIGHT) {
            TriggerDebounceNav(true);
            return 1;
        } else if (pKey->vkCode == VK_PRIOR || pKey->vkCode == VK_LEFT) {
            TriggerDebounceNav(false);
            return 1;
        }
    }
    return CallNextHookEx(g_keyboardHook, nCode, wParam, lParam);
}

class PptControllerDock : public QDockWidget {
public:
    QListWidget* thumbnailList;
    QLabel* statusLabel;
    QLabel* activePreviewLabel;
    QLabel* nextPreviewLabel;
    QPushButton* btnPointer;
    QPushButton* btnBlackout;
    QPushButton* btnReload;

    PptControllerDock(QWidget* parent = nullptr);
    bool eventFilter(QObject* watched, QEvent* event) override;
    void clearThumbnails();
    void appendThumbnail(const std::string& imagePath, int index);
    void loadThumbnails(const std::vector<std::string>& imagePaths);
    void updateDualPreview(const std::vector<std::string>& imagePaths, int currentIndex);
    void setSelectedIndex(int index);
    void setStatusText(const QString& text);
};

static PptControllerDock* g_dock = nullptr;

struct ppt_source_data {
    obs_source_t* source;
    gs_texture_t* static_texture = nullptr;
    uint32_t static_cx = 1920;
    uint32_t static_cy = 1080;
    gs_texture_t* live_texture = nullptr;
    uint32_t live_cx = 1920;
    uint32_t live_cy = 1080;

    std::vector<std::string> slide_paths;
    std::mutex paths_mtx;
    std::string current_ppt_file;
    uint64_t last_write_time = 0;
    int current_index = 0;
    bool is_blackout = false;
    bool live_anim_mode = false;
    bool is_pdf_file = false;

    HWND slideShowHwnd = NULL;
    IDispatch* pApp = nullptr;
    IDispatch* pPres = nullptr;
    IDispatch* pSlideShowView = nullptr;
};

static uint64_t GetFileLastWriteTime(const std::string& utf8Path) {
    if (utf8Path.empty()) return 0;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, NULL, 0);
    if (wlen <= 1) return 0;
    std::wstring wPath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, &wPath[0], wlen);
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (GetFileAttributesExW(wPath.c_str(), GetFileExInfoStandard, &fad)) {
        ULARGE_INTEGER uli;
        uli.LowPart = fad.ftLastWriteTime.dwLowDateTime;
        uli.HighPart = fad.ftLastWriteTime.dwHighDateTime;
        return uli.QuadPart;
    }
    return 0;
}

static QPixmap LoadScaledPixmapFast(const std::string& path, int targetW, int targetH) {
    QImageReader reader(QString::fromStdString(path));
    QSize origSize = reader.size();
    if (origSize.isValid()) {
        origSize.scale(targetW, targetH, Qt::KeepAspectRatio);
        reader.setScaledSize(origSize);
    }
    return QPixmap::fromImage(reader.read());
}

static HRESULT AutoWrap(int autoType, VARIANT* pvResult, IDispatch* pDisp, LPCOLESTR ptName, int cArgs...) {
    if (!pDisp) return E_INVALIDARG;
    va_list marker;
    va_start(marker, cArgs);
    DISPPARAMS dp = { NULL, NULL, 0, 0 };
    DISPID dispidNamed = DISPID_PROPERTYPUT;
    DISPID dispID;
    HRESULT hr = pDisp->GetIDsOfNames(IID_NULL, (LPOLESTR*)&ptName, 1, LOCALE_USER_DEFAULT, &dispID);
    if (FAILED(hr)) { va_end(marker); return hr; }
    VARIANT* pArgs = new VARIANT[cArgs + 1];
    for (int i = 0; i < cArgs; i++) pArgs[i] = va_arg(marker, VARIANT);
    dp.cArgs = cArgs;
    dp.rgvarg = pArgs;
    if (autoType & DISPATCH_PROPERTYPUT) {
        dp.cNamedArgs = 1;
        dp.rgdispidNamedArgs = &dispidNamed;
    }
    hr = pDisp->Invoke(dispID, IID_NULL, LOCALE_SYSTEM_DEFAULT, autoType, &dp, pvResult, NULL, NULL);
    delete[] pArgs;
    va_end(marker);
    return hr;
}

static void CleanupPowerPointSession(ppt_source_data* data) {
    if (!data) return;
    if (data->pSlideShowView) { AutoWrap(DISPATCH_METHOD, NULL, data->pSlideShowView, L"Exit", 0); data->pSlideShowView->Release(); data->pSlideShowView = nullptr; }
    if (data->pPres) { AutoWrap(DISPATCH_METHOD, NULL, data->pPres, L"Close", 0); data->pPres->Release(); data->pPres = nullptr; }
    if (data->pApp) { AutoWrap(DISPATCH_METHOD, NULL, data->pApp, L"Quit", 0); data->pApp->Release(); data->pApp = nullptr; }
    data->slideShowHwnd = NULL;
}

static void ppt_goto_slide(ppt_source_data* data, int index) {
    if (!data) return;
    std::string targetPath;
    std::vector<std::string> pathsCopy;
    {
        std::lock_guard<std::mutex> lock(data->paths_mtx);
        if (data->slide_paths.empty()) return;
        index = std::clamp(index, 0, (int)data->slide_paths.size() - 1);
        data->current_index = index;
        targetPath = data->slide_paths[index];
        pathsCopy = data->slide_paths;
    }

    if (!data->is_pdf_file && data->live_anim_mode && data->pSlideShowView) {
        VARIANT argReset; VariantInit(&argReset); argReset.vt = VT_I4; argReset.lVal = -1;
        VARIANT argSlideNum; VariantInit(&argSlideNum); argSlideNum.vt = VT_I4; argSlideNum.lVal = index + 1;
        // Args di IDispatch::Invoke urutan terbalik (arg2 dulu, lalu arg1)
        AutoWrap(DISPATCH_METHOD, NULL, data->pSlideShowView, L"GotoSlide", 2, argReset, argSlideNum);
    }

    QImage img(QString::fromStdString(targetPath));
    if (!img.isNull()) {
        QImage bgraImg = img.convertToFormat(QImage::Format_ARGB32);
        uint32_t w = static_cast<uint32_t>(bgraImg.width());
        uint32_t h = static_cast<uint32_t>(bgraImg.height());
        const uint8_t* bits = bgraImg.constBits();

        obs_enter_graphics();
        if (data->static_texture) gs_texture_destroy(data->static_texture);
        data->static_texture = gs_texture_create(w, h, GS_BGRA, 1, &bits, 0);
        data->static_cx = w;
        data->static_cy = h;
        obs_leave_graphics();
    }

    // Sinkronkan juga semua instance duplikat yang membuka file yang sama
    {
        std::lock_guard<std::mutex> slock(g_sourcesMtx);
        for (auto* other : g_allSources) {
            if (other != data && other->current_ppt_file == data->current_ppt_file) {
                std::lock_guard<std::mutex> plock(other->paths_mtx);
                if (!other->slide_paths.empty() && index < (int)other->slide_paths.size()) {
                    other->current_index = index;
                    QImage oImg(QString::fromStdString(other->slide_paths[index]));
                    if (!oImg.isNull()) {
                        QImage oBgra = oImg.convertToFormat(QImage::Format_ARGB32);
                        uint32_t ow = (uint32_t)oBgra.width();
                        uint32_t oh = (uint32_t)oBgra.height();
                        const uint8_t* obits = oBgra.constBits();
                        obs_enter_graphics();
                        if (other->static_texture) gs_texture_destroy(other->static_texture);
                        other->static_texture = gs_texture_create(ow, oh, GS_BGRA, 1, &obits, 0);
                        other->static_cx = ow;
                        other->static_cy = oh;
                        obs_leave_graphics();
                    }
                }
            }
        }
    }

    if (g_dock && g_activeSource == data) {
        g_dock->setSelectedIndex(index);
        g_dock->updateDualPreview(pathsCopy, index);
    }
}

static void RenderPdfProgressive(ppt_source_data* data, const std::wstring& wPdfPath, const std::wstring& outDir, int savedIndex, uint64_t gen) {
    std::wstring psScriptPath = outDir + L"\\render_pdf.ps1";
    std::string psContent =
        "param([string]$pdfPath, [string]$outDir)\r\n"
        "Add-Type -AssemblyName System.Runtime.WindowsRuntime\r\n"
        "$asTaskGeneric = ([System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object { $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1' })[0]\r\n"
        "$asTaskAction = ([System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object { $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncAction' })[0]\r\n"
        "function Await($WinRtTask, $ResultType) { $t = $asTaskGeneric.MakeGenericMethod($ResultType).Invoke($null, @($WinRtTask)); $t.Wait(-1) | Out-Null; return $t.Result }\r\n"
        "function AwaitAction($WinRtTask) { $t = $asTaskAction.Invoke($null, @($WinRtTask)); $t.Wait(-1) | Out-Null }\r\n"
        "[Windows.Storage.StorageFile, Windows.Storage, ContentType=WindowsRuntime] | Out-Null\r\n"
        "[Windows.Data.Pdf.PdfDocument, Windows.Data.Pdf, ContentType=WindowsRuntime] | Out-Null\r\n"
        "[Windows.Storage.Streams.IRandomAccessStream, Windows.Storage.Streams, ContentType=WindowsRuntime] | Out-Null\r\n"
        "$file = Await ([Windows.Storage.StorageFile]::GetFileFromPathAsync($pdfPath)) ([Windows.Storage.StorageFile])\r\n"
        "$pdf = Await ([Windows.Data.Pdf.PdfDocument]::LoadFromFileAsync($file)) ([Windows.Data.Pdf.PdfDocument])\r\n"
        "$folder = Await ([Windows.Storage.StorageFolder]::GetFolderFromPathAsync($outDir)) ([Windows.Storage.StorageFolder])\r\n"
        "for ($i = 0; $i -lt $pdf.PageCount; $i++) {\r\n"
        "    $page = $pdf.GetPage($i)\r\n"
        "    $opts = New-Object Windows.Data.Pdf.PdfPageRenderOptions\r\n"
        "    $opts.DestinationWidth = 1600\r\n"
        "    if ($page.Size.Width -gt 0) { $opts.DestinationHeight = [uint32](1600 * ($page.Size.Height / $page.Size.Width)) }\r\n"
        "    $tmp = \"Slide$($i + 1).tmp\"; $fin = \"Slide$($i + 1).PNG\"\r\n"
        "    $outFile = Await ($folder.CreateFileAsync($tmp, [Windows.Storage.CreationCollisionOption]::ReplaceExisting)) ([Windows.Storage.StorageFile])\r\n"
        "    $stream = Await ($outFile.OpenAsync([Windows.Storage.FileAccessMode]::ReadWrite)) ([Windows.Storage.Streams.IRandomAccessStream])\r\n"
        "    AwaitAction ($page.RenderToStreamAsync($stream, $opts))\r\n"
        "    $stream.Dispose(); $page.Dispose()\r\n"
        "    Move-Item -Path \"$outDir\\$tmp\" -Destination \"$outDir\\$fin\" -Force\r\n"
        "}\r\n"
        "Set-Content -Path \"$outDir\\done.txt\" -Value '1'\r\n";

    std::ofstream ofs(fs::path(psScriptPath), std::ios::binary);
    ofs.write(psContent.data(), psContent.size());
    ofs.close();

    std::wstring cmdLine = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" + psScriptPath + L"\" -pdfPath \"" + wPdfPath + L"\" -outDir \"" + outDir + L"\"";
    STARTUPINFOW si = {}; si.cb = sizeof(si); si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};
    std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end()); cmdBuf.push_back(L'\0');

    if (!CreateProcessW(NULL, cmdBuf.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        if (g_dock) QMetaObject::invokeMethod(g_dock, []() { g_dock->setStatusText("Error: Gagal menjalankan PDF Renderer."); }, Qt::QueuedConnection);
        return;
    }

    { std::lock_guard<std::mutex> lock(data->paths_mtx); data->slide_paths.clear(); }
    if (g_dock) QMetaObject::invokeMethod(g_dock, []() { g_dock->clearThumbnails(); }, Qt::QueuedConnection);

    int nextPage = 1;
    bool firstDisplayed = false;
    fs::path doneFile = fs::path(outDir) / L"done.txt";

    while (g_loadGeneration.load() == gen) {
        std::wstring wImg = outDir + L"\\Slide" + std::to_wstring(nextPage) + L".PNG";
        if (fs::exists(fs::path(wImg))) {
            int ulen = WideCharToMultiByte(CP_UTF8, 0, wImg.c_str(), -1, NULL, 0, NULL, NULL);
            std::string uImg(ulen - 1, 0);
            WideCharToMultiByte(CP_UTF8, 0, wImg.c_str(), -1, &uImg[0], ulen, NULL, NULL);
            int idx = nextPage - 1;
            { std::lock_guard<std::mutex> lock(data->paths_mtx); data->slide_paths.push_back(uImg); }

            if (g_dock) QMetaObject::invokeMethod(g_dock, [uImg, idx]() { if (g_dock) g_dock->appendThumbnail(uImg, idx); }, Qt::QueuedConnection);

            if (!firstDisplayed && (idx == savedIndex || (savedIndex == 0 && idx == 0))) {
                firstDisplayed = true;
                QMetaObject::invokeMethod(qApp, [data, idx]() { ppt_goto_slide(data, idx); }, Qt::QueuedConnection);
            } else if (firstDisplayed && idx == data->current_index + 1) {
                QMetaObject::invokeMethod(qApp, [data]() {
                    if (g_dock && g_activeSource == data) {
                        std::lock_guard<std::mutex> lock(data->paths_mtx);
                        g_dock->updateDualPreview(data->slide_paths, data->current_index);
                    }
                }, Qt::QueuedConnection);
            }
            nextPage++;
        } else {
            if (fs::exists(doneFile)) break;
            if (WaitForSingleObject(pi.hProcess, 40) == WAIT_OBJECT_0 && !fs::exists(fs::path(wImg))) break;
        }
    }

    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    if (g_loadGeneration.load() == gen) {
        if (!firstDisplayed && nextPage > 1) QMetaObject::invokeMethod(qApp, [data]() { ppt_goto_slide(data, 0); }, Qt::QueuedConnection);
        if (g_dock) {
            int total = nextPage - 1;
            QMetaObject::invokeMethod(g_dock, [data, total]() {
                if (g_dock && total > 0) g_dock->setStatusText(QString("Slide %1 dari %2 | Auto-Sync ON").arg(data->current_index + 1).arg(total));
                else if (g_dock) g_dock->setStatusText("Error: Gagal membaca halaman PDF.");
            }, Qt::QueuedConnection);
        }
    }
}

static std::vector<std::string> LoadPowerPointCom(ppt_source_data* data, const std::wstring& wFilePath, const std::wstring& outDir, std::string& outError) {
    std::vector<std::string> results;
    CleanupPowerPointSession(data);
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    CLSID clsid;
    if (FAILED(CLSIDFromProgID(L"PowerPoint.Application", &clsid)) ||
        FAILED(CoCreateInstance(clsid, NULL, CLSCTX_LOCAL_SERVER, IID_IDispatch, (void**)&data->pApp)) || !data->pApp) {
        outError = "Gagal menjalankan PowerPoint Desktop.";
        return results;
    }

    VARIANT argVis; VariantInit(&argVis); argVis.vt = VT_I4; argVis.lVal = -1;
    AutoWrap(DISPATCH_PROPERTYPUT, NULL, data->pApp, L"Visible", 1, argVis);
    VARIANT argWin; VariantInit(&argWin); argWin.vt = VT_I4; argWin.lVal = 2;
    AutoWrap(DISPATCH_PROPERTYPUT, NULL, data->pApp, L"WindowState", 1, argWin);

    VARIANT vPresSet; VariantInit(&vPresSet);
    if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vPresSet, data->pApp, L"Presentations", 0)) && vPresSet.pdispVal) {
        IDispatch* pPresSet = vPresSet.pdispVal;
        VARIANT aW, aU, aR, aF, vPres;
        VariantInit(&aW); aW.vt = VT_I4; aW.lVal = -1;
        VariantInit(&aU); aU.vt = VT_I4; aU.lVal = 0;
        VariantInit(&aR); aR.vt = VT_I4; aR.lVal = -1;
        VariantInit(&aF); aF.vt = VT_BSTR; aF.bstrVal = SysAllocString(wFilePath.c_str());
        VariantInit(&vPres);

        if (SUCCEEDED(AutoWrap(DISPATCH_METHOD, &vPres, pPresSet, L"Open", 4, aW, aU, aR, aF)) && vPres.pdispVal) {
            data->pPres = vPres.pdispVal;
            int count = 0;
            VARIANT vSlides; VariantInit(&vSlides);
            if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vSlides, data->pPres, L"Slides", 0)) && vSlides.pdispVal) {
                VARIANT vCount; VariantInit(&vCount);
                if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vCount, vSlides.pdispVal, L"Count", 0))) count = vCount.lVal;
                vSlides.pdispVal->Release();
            }

            VARIANT aH, aWd, aFl, aP;
            VariantInit(&aH); aH.vt = VT_I4; aH.lVal = 1080;
            VariantInit(&aWd); aWd.vt = VT_I4; aWd.lVal = 1920;
            VariantInit(&aFl); aFl.vt = VT_BSTR; aFl.bstrVal = SysAllocString(L"PNG");
            VariantInit(&aP); aP.vt = VT_BSTR; aP.bstrVal = SysAllocString(outDir.c_str());
            HRESULT hr = AutoWrap(DISPATCH_METHOD, NULL, data->pPres, L"Export", 4, aH, aWd, aFl, aP);
            SysFreeString(aFl.bstrVal); SysFreeString(aP.bstrVal);

            if (SUCCEEDED(hr) && count > 0) {
                for (int i = 1; i <= count; ++i) {
                    std::wstring wImg = outDir + L"\\Slide" + std::to_wstring(i) + L".PNG";
                    if (fs::exists(fs::path(wImg))) {
                        int ulen = WideCharToMultiByte(CP_UTF8, 0, wImg.c_str(), -1, NULL, 0, NULL, NULL);
                        std::string uImg(ulen - 1, 0);
                        WideCharToMultiByte(CP_UTF8, 0, wImg.c_str(), -1, &uImg[0], ulen, NULL, NULL);
                        results.push_back(uImg);
                    }
                }
            }

            if (data->live_anim_mode) {
                VARIANT vSSS; VariantInit(&vSSS);
                if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vSSS, data->pPres, L"SlideShowSettings", 0)) && vSSS.pdispVal) {
                    VARIANT aST; VariantInit(&aST); aST.vt = VT_I4; aST.lVal = 2;
                    AutoWrap(DISPATCH_PROPERTYPUT, NULL, vSSS.pdispVal, L"ShowType", 1, aST);
                    VARIANT vSSW; VariantInit(&vSSW);
                    if (SUCCEEDED(AutoWrap(DISPATCH_METHOD, &vSSW, vSSS.pdispVal, L"Run", 0)) && vSSW.pdispVal) {
                        VARIANT vHwnd; VariantInit(&vHwnd);
                        if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vHwnd, vSSW.pdispVal, L"HWND", 0))) {
                            data->slideShowHwnd = (HWND)(INT_PTR)vHwnd.lVal;
                            SetWindowPos(data->slideShowHwnd, HWND_BOTTOM, -32000, -32000, 1920, 1080, SWP_NOACTIVATE);
                        }
                        VARIANT vView; VariantInit(&vView);
                        if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vView, vSSW.pdispVal, L"View", 0)) && vView.pdispVal) data->pSlideShowView = vView.pdispVal;
                        vSSW.pdispVal->Release();
                    }
                    vSSS.pdispVal->Release();
                }
            } else {
                CleanupPowerPointSession(data);
            }
        } else {
            outError = "PowerPoint gagal membuka file.";
            CleanupPowerPointSession(data);
        }
        SysFreeString(aF.bstrVal);
        pPresSet->Release();
    }
    return results;
}

void ppt_next_slide() {
    if (!g_activeSource) return;
    size_t count = 0; int curIdx = 0;
    { std::lock_guard<std::mutex> lock(g_activeSource->paths_mtx); count = g_activeSource->slide_paths.size(); curIdx = g_activeSource->current_index; }
    if (count == 0) return;

    if (curIdx + 1 < (int)count) {
        ppt_goto_slide(g_activeSource, curIdx + 1);
    }
}

void ppt_prev_slide() {
    if (!g_activeSource) return;
    size_t count = 0; int curIdx = 0;
    { std::lock_guard<std::mutex> lock(g_activeSource->paths_mtx); count = g_activeSource->slide_paths.size(); curIdx = g_activeSource->current_index; }
    if (count == 0) return;

    if (curIdx - 1 >= 0) {
        ppt_goto_slide(g_activeSource, curIdx - 1);
    }
}

static void PerformPptLoad(ppt_source_data* data, bool preserveSlideIndex) {
    if (!data || data->current_ppt_file.empty()) return;
    int savedIndex = preserveSlideIndex ? data->current_index : 0;
    uint64_t gen = ++g_loadGeneration;

    std::string winPathStr = data->current_ppt_file;
    std::replace(winPathStr.begin(), winPathStr.end(), '/', '\\');
    int wlen = MultiByteToWideChar(CP_UTF8, 0, winPathStr.c_str(), -1, NULL, 0);
    std::wstring wFilePath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, winPathStr.c_str(), -1, &wFilePath[0], wlen);

    fs::path fsFile(wFilePath);
    if (!fs::exists(fsFile)) {
        if (g_dock) QMetaObject::invokeMethod(g_dock, []() { g_dock->setStatusText("Error: File tidak ditemukan."); }, Qt::QueuedConnection);
        return;
    }

    std::wstring ext = fsFile.extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
    data->is_pdf_file = (ext == L".pdf");
    data->last_write_time = GetFileLastWriteTime(data->current_ppt_file);

    wchar_t tempPath[MAX_PATH]; GetTempPathW(MAX_PATH, tempPath);
    std::wstring outDir = std::wstring(tempPath) + L"obs_vmix_ppt_" + std::to_wstring(GetTickCount64());
    fs::create_directories(outDir);

    if (g_dock) QMetaObject::invokeMethod(g_dock, []() { g_dock->setStatusText("Memuat halaman pertama..."); }, Qt::QueuedConnection);

    if (data->is_pdf_file) {
        CleanupPowerPointSession(data);
        std::thread([data, wFilePath, outDir, savedIndex, gen]() {
            RenderPdfProgressive(data, wFilePath, outDir, savedIndex, gen);
        }).detach();
        return;
    }

    std::string errMsg;
    auto paths = LoadPowerPointCom(data, wFilePath, outDir, errMsg);
    if (!paths.empty()) {
        { std::lock_guard<std::mutex> lock(data->paths_mtx); data->slide_paths = paths; }
        if (savedIndex >= (int)paths.size()) savedIndex = 0;
        ppt_goto_slide(data, savedIndex);
        if (g_dock) {
            QMetaObject::invokeMethod(g_dock, [paths, savedIndex]() {
                g_dock->loadThumbnails(paths);
                g_dock->setSelectedIndex(savedIndex);
                g_dock->updateDualPreview(paths, savedIndex);
            }, Qt::QueuedConnection);
        }
    } else if (g_dock) {
        QString qErr = QString::fromStdString(errMsg);
        QMetaObject::invokeMethod(g_dock, [qErr]() { g_dock->setStatusText("Error: " + qErr); }, Qt::QueuedConnection);
    }
}

void ppt_reload_current() {
    if (g_activeSource) PerformPptLoad(g_activeSource, true);
}

PptControllerDock::PptControllerDock(QWidget* parent) : QDockWidget("PPT & PDF Controller v1.1 (vMix Style)", parent) {
    QWidget* container = new QWidget(this);
    QVBoxLayout* mainLayout = new QVBoxLayout(container);
    QHBoxLayout* dualPreviewLayout = new QHBoxLayout();

    QVBoxLayout* activeCol = new QVBoxLayout();
    QLabel* activeTitle = new QLabel("ACTIVE (LIVE)");
    activeTitle->setAlignment(Qt::AlignCenter);
    activeTitle->setStyleSheet("font-weight: bold; color: #e74c3c;");
    activePreviewLabel = new QLabel("No Slide");
    activePreviewLabel->setFixedSize(192, 108);
    activePreviewLabel->setAlignment(Qt::AlignCenter);
    activePreviewLabel->setStyleSheet("background-color: #111; border: 2px solid #e74c3c; color: #aaa;");
    activeCol->addWidget(activeTitle); activeCol->addWidget(activePreviewLabel, 0, Qt::AlignCenter);

    QVBoxLayout* nextCol = new QVBoxLayout();
    QLabel* nextTitle = new QLabel("NEXT SLIDE (PREVIEW)");
    nextTitle->setAlignment(Qt::AlignCenter);
    nextTitle->setStyleSheet("font-weight: bold; color: #2ecc71;");
    nextPreviewLabel = new QLabel("End of Deck");
    nextPreviewLabel->setFixedSize(192, 108);
    nextPreviewLabel->setAlignment(Qt::AlignCenter);
    nextPreviewLabel->setStyleSheet("background-color: #111; border: 2px solid #2ecc71; color: #aaa;");
    nextCol->addWidget(nextTitle); nextCol->addWidget(nextPreviewLabel, 0, Qt::AlignCenter);

    dualPreviewLayout->addLayout(activeCol); dualPreviewLayout->addLayout(nextCol);
    statusLabel = new QLabel("Belum ada file PPT / PDF dimuat.");

    thumbnailList = new QListWidget();
    thumbnailList->setViewMode(QListView::IconMode);
    thumbnailList->setIconSize(QSize(144, 81));
    thumbnailList->setResizeMode(QListView::Adjust);
    thumbnailList->setSpacing(6);

    qApp->installEventFilter(this);
    thumbnailList->installEventFilter(this);

    QHBoxLayout* btnLayout = new QHBoxLayout();
    QPushButton* btnPrev = new QPushButton("Prev");
    QPushButton* btnNext = new QPushButton("Next");
    btnReload = new QPushButton("Reload");
    btnBlackout = new QPushButton("Blackout"); btnBlackout->setCheckable(true);
    btnPointer = new QPushButton("Pointer: ON"); btnPointer->setCheckable(true); btnPointer->setChecked(true);

    btnLayout->addWidget(btnPrev); btnLayout->addWidget(btnNext); btnLayout->addWidget(btnReload);
    btnLayout->addWidget(btnBlackout); btnLayout->addWidget(btnPointer);

    mainLayout->addLayout(dualPreviewLayout); mainLayout->addWidget(statusLabel);
    mainLayout->addWidget(thumbnailList); mainLayout->addLayout(btnLayout);
    setWidget(container);

    connect(thumbnailList, &QListWidget::currentRowChanged, [](int row) { if (g_activeSource && row >= 0) ppt_goto_slide(g_activeSource, row); });
    connect(btnNext, &QPushButton::clicked, []() { ppt_next_slide(); });
    connect(btnPrev, &QPushButton::clicked, []() { ppt_prev_slide(); });
    connect(btnReload, &QPushButton::clicked, []() { ppt_reload_current(); });
    connect(btnBlackout, &QPushButton::toggled, [](bool checked) { if (g_activeSource) g_activeSource->is_blackout = checked; });
    connect(btnPointer, &QPushButton::toggled, [this](bool checked) { g_pointerEnabled = checked; btnPointer->setText(checked ? "Pointer: ON" : "Pointer: OFF"); });
}

bool PptControllerDock::eventFilter(QObject* watched, QEvent* event) {
    if (g_pointerEnabled && g_activeSource && (event->type() == QEvent::KeyPress || event->type() == QEvent::ShortcutOverride)) {
        QKeyEvent* keyEvent = static_cast<QKeyEvent*>(event);
        int k = keyEvent->key();
        if (k == Qt::Key_Right || k == Qt::Key_PageDown || (watched == thumbnailList && k == Qt::Key_Down)) {
            if (event->type() == QEvent::KeyPress) TriggerDebounceNav(true);
            event->accept();
            return true;
        } else if (k == Qt::Key_Left || k == Qt::Key_PageUp || (watched == thumbnailList && k == Qt::Key_Up)) {
            if (event->type() == QEvent::KeyPress) TriggerDebounceNav(false);
            event->accept();
            return true;
        }
    }
    return QDockWidget::eventFilter(watched, event);
}

void PptControllerDock::setStatusText(const QString& text) { statusLabel->setText(text); }
void PptControllerDock::clearThumbnails() { thumbnailList->clear(); }

void PptControllerDock::appendThumbnail(const std::string& imagePath, int index) {
    QPixmap pix = LoadScaledPixmapFast(imagePath, 144, 81);
    thumbnailList->addItem(new QListWidgetItem(QIcon(pix), QString("Slide %1").arg(index + 1)));
    statusLabel->setText(QString("Memuat halaman... (%1 slide siap)").arg(thumbnailList->count()));
}

void PptControllerDock::updateDualPreview(const std::vector<std::string>& imagePaths, int currentIndex) {
    if (currentIndex >= 0 && currentIndex < (int)imagePaths.size()) {
        activePreviewLabel->setPixmap(LoadScaledPixmapFast(imagePaths[currentIndex], 192, 108));
    }
    int nextIndex = currentIndex + 1;
    if (nextIndex >= 0 && nextIndex < (int)imagePaths.size()) {
        nextPreviewLabel->setPixmap(LoadScaledPixmapFast(imagePaths[nextIndex], 192, 108));
    } else {
        nextPreviewLabel->clear();
        nextPreviewLabel->setText("End of Presentation");
    }
}

void PptControllerDock::loadThumbnails(const std::vector<std::string>& imagePaths) {
    thumbnailList->clear();
    for (size_t i = 0; i < imagePaths.size(); ++i) {
        QPixmap pix = LoadScaledPixmapFast(imagePaths[i], 144, 81);
        thumbnailList->addItem(new QListWidgetItem(QIcon(pix), QString("Slide %1").arg(i + 1)));
    }
    statusLabel->setText(QString("Total Slide: %1 (Auto-Sync ON)").arg(imagePaths.size()));
}

void PptControllerDock::setSelectedIndex(int index) {
    thumbnailList->blockSignals(true);
    thumbnailList->setCurrentRow(index);
    thumbnailList->blockSignals(false);
    statusLabel->setText(QString("Slide %1 dari %2 | Auto-Sync ON").arg(index + 1).arg(thumbnailList->count()));
}

static const char* ppt_get_name(void* unused) { UNUSED_PARAMETER(unused); return "PowerPoint / PDF Presentation (vMix Style)"; }

static void ppt_update(void* data_ptr, obs_data_t* settings) {
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    const char* file = obs_data_get_string(settings, "ppt_file");
    bool animMode = obs_data_get_bool(settings, "live_anim_mode");
    bool fileChanged = (file && *file && data->current_ppt_file != file);
    bool modeChanged = (data->live_anim_mode != animMode);
    data->live_anim_mode = animMode;
    if (fileChanged || (modeChanged && !data->current_ppt_file.empty())) {
        if (fileChanged) data->current_ppt_file = file;
        g_activeSource = data;
        PerformPptLoad(data, modeChanged && !fileChanged);
    }
}

static void* ppt_create(obs_data_t* settings, obs_source_t* source) {
    auto* data = new ppt_source_data();
    data->source = source;
    {
        std::lock_guard<std::mutex> lock(g_sourcesMtx);
        g_allSources.push_back(data);
    }
    g_activeSource = data;
    ppt_update(data, settings);
    return data;
}

static void ppt_destroy(void* data_ptr) {
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    {
        std::lock_guard<std::mutex> lock(g_sourcesMtx);
        g_allSources.erase(std::remove(g_allSources.begin(), g_allSources.end(), data), g_allSources.end());
    }
    if (g_activeSource == data) g_activeSource = nullptr;
    CleanupPowerPointSession(data);
    obs_enter_graphics();
    if (data->static_texture) gs_texture_destroy(data->static_texture);
    if (data->live_texture) gs_texture_destroy(data->live_texture);
    obs_leave_graphics();
    delete data;
}

static void ppt_defaults(obs_data_t* settings) { obs_data_set_default_bool(settings, "live_anim_mode", false); }

static obs_properties_t* ppt_properties(void* unused) {
    UNUSED_PARAMETER(unused);
    obs_properties_t* props = obs_properties_create();
    obs_properties_add_path(props, "ppt_file", "File Presentasi (.pptx / .ppt / .pdf)", OBS_PATH_FILE, "Presentation Files (*.pptx *.ppt *.pdf)", NULL);
    obs_properties_add_bool(props, "live_anim_mode", "Live Animation & Video Mode (Khusus .pptx/.ppt beranimasi atau video)");
    return props;
}

static void ppt_video_tick(void* data_ptr, float seconds) {
    UNUSED_PARAMETER(seconds);
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    if (data->is_pdf_file || !data->live_anim_mode || !data->slideShowHwnd || !IsWindow(data->slideShowHwnd)) return;

    RECT rc; GetClientRect(data->slideShowHwnd, &rc);
    uint32_t w = rc.right - rc.left; uint32_t h = rc.bottom - rc.top;
    if (w == 0 || h == 0) return;

    HDC hdcWindow = GetDC(data->slideShowHwnd);
    HDC hdcMem = CreateCompatibleDC(hdcWindow);
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bmi.bmiHeader.biWidth = w; bmi.bmiHeader.biHeight = -(LONG)h;
    bmi.bmiHeader.biPlanes = 1; bmi.bmiHeader.biBitCount = 32; bmi.bmiHeader.biCompression = BI_RGB;

    void* pBits = nullptr;
    HBITMAP hBitmap = CreateDIBSection(hdcMem, &bmi, DIB_RGB_COLORS, &pBits, NULL, 0);
    if (hBitmap && pBits) {
        HGDIOBJ hOld = SelectObject(hdcMem, hBitmap);
        PrintWindow(data->slideShowHwnd, hdcMem, 2);
        uint32_t* pixels = static_cast<uint32_t*>(pBits);
        size_t totalPixels = static_cast<size_t>(w) * static_cast<size_t>(h);
        for (size_t i = 0; i < totalPixels; ++i) pixels[i] |= 0xFF000000;

        obs_enter_graphics();
        if (!data->live_texture || data->live_cx != w || data->live_cy != h) {
            if (data->live_texture) gs_texture_destroy(data->live_texture);
            data->live_texture = gs_texture_create(w, h, GS_BGRX, 1, nullptr, GS_DYNAMIC);
            data->live_cx = w; data->live_cy = h;
        }
        if (data->live_texture) gs_texture_set_image(data->live_texture, (const uint8_t*)pBits, w * 4, false);
        obs_leave_graphics();

        SelectObject(hdcMem, hOld);
        DeleteObject(hBitmap);
    }
    DeleteDC(hdcMem);
    ReleaseDC(data->slideShowHwnd, hdcWindow);
}

static void ppt_render(void* data_ptr, gs_effect_t* effect) {
    UNUSED_PARAMETER(effect);
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    if (data->is_blackout) return;
    if (!data->is_pdf_file && data->live_anim_mode && data->live_texture) {
        obs_source_draw(data->live_texture, 0, 0, data->live_cx, data->live_cy, false);
    } else if (data->static_texture) {
        obs_source_draw(data->static_texture, 0, 0, data->static_cx, data->static_cy, false);
    }
}

static uint32_t ppt_get_width(void* data_ptr) {
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    return (!data->is_pdf_file && data->live_anim_mode && data->live_texture) ? data->live_cx : (data->static_texture ? data->static_cx : 1920);
}

static uint32_t ppt_get_height(void* data_ptr) {
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    return (!data->is_pdf_file && data->live_anim_mode && data->live_texture) ? data->live_cy : (data->static_texture ? data->static_cy : 1080);
}

static struct obs_source_info ppt_source_info = {};

bool obs_module_load(void) {
    ppt_source_info.id = "vmix_ppt_source";
    ppt_source_info.type = OBS_SOURCE_TYPE_INPUT;
    ppt_source_info.output_flags = OBS_SOURCE_VIDEO;
    ppt_source_info.get_name = ppt_get_name;
    ppt_source_info.create = ppt_create;
    ppt_source_info.destroy = ppt_destroy;
    ppt_source_info.update = ppt_update;
    ppt_source_info.get_defaults = ppt_defaults;
    ppt_source_info.get_properties = ppt_properties;
    ppt_source_info.video_tick = ppt_video_tick;
    ppt_source_info.video_render = ppt_render;
    ppt_source_info.get_width = ppt_get_width;
    ppt_source_info.get_height = ppt_get_height;
    obs_register_source(&ppt_source_info);

    QMainWindow* mainWin = static_cast<QMainWindow*>(obs_frontend_get_main_window());
    if (mainWin) {
        g_dock = new PptControllerDock(mainWin);
        obs_frontend_add_dock_by_id("vmix_ppt_dock", "PPT & PDF Controller v1.1 (vMix Style)", g_dock);
    }

    g_keyboardHook = SetWindowsHookEx(WH_KEYBOARD_LL, LowLevelKeyboardProc, GetModuleHandle(NULL), 0);

    g_watcherRunning = true;
    g_watcherThread = std::thread([]() {
        while (g_watcherRunning) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2000));
            if (g_activeSource && !g_activeSource->current_ppt_file.empty()) {
                uint64_t mod = GetFileLastWriteTime(g_activeSource->current_ppt_file);
                if (mod > 0 && g_activeSource->last_write_time > 0 && mod > g_activeSource->last_write_time) {
                    g_activeSource->last_write_time = mod;
                    QMetaObject::invokeMethod(qApp, []() { ppt_reload_current(); }, Qt::QueuedConnection);
                }
            }
        }
    });
    return true;
}

void obs_module_unload(void) {
    g_loadGeneration++;
    g_watcherRunning = false;
    if (g_watcherThread.joinable()) g_watcherThread.join();
    if (g_keyboardHook) { UnhookWindowsHookEx(g_keyboardHook); g_keyboardHook = NULL; }
}
// === END OF FILE ===
