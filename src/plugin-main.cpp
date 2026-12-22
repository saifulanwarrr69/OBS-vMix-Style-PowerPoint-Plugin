#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/platform.h>

#include <QWidget>
#include <QTabWidget>
#include <QListWidget>
#include <QPushButton>
#include <QCheckBox>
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
#include <QFileDialog>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QFile>
#include <QDir>
#include <QStandardPaths>
#include <QTimer>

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
#include <functional>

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
void ppt_switch_file(const std::string& utf8Path);
void ppt_clear_active_source();
void ppt_video_control(const wchar_t* action); // L"Play", L"Pause", L"Stop"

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

class PptControllerWidget : public QWidget {
public:
    QTabWidget* tabWidget;
    QListWidget* thumbnailList;
    QListWidget* playlistWidget;
    QLabel* statusLabel;
    QLabel* activePreviewLabel;
    QLabel* nextPreviewLabel;
    QPushButton* btnPointer;
    QPushButton* btnBlackout;
    QPushButton* btnReload;

    // Bar Kontrol Video (hanya tampil jika slide aktif terdeteksi memiliki video)
    QWidget* videoControlBar;
    QPushButton* btnVideoPlay;
    QPushButton* btnVideoPause;
    QPushButton* btnVideoStop;
    QCheckBox* chkAutoPlayVideo;

    QStringList savedPlaylist;

    PptControllerWidget(QWidget* parent = nullptr);
    bool eventFilter(QObject* watched, QEvent* event) override;
    void clearThumbnails();
    void appendThumbnail(const std::string& imagePath, int index);
    void loadThumbnails(const std::vector<std::string>& imagePaths, const std::vector<bool>& hasVideo);
    void updateDualPreview(const std::vector<std::string>& imagePaths, int currentIndex);
    void setSelectedIndex(int index);
    void setStatusText(const QString& text);
    void setVideoBarVisible(bool visible);
    void setAutoPlayChecked(bool checked);

    void addFileToPlaylist(const QString& filePath, bool autoSave = true);
    void removeSelectedPlaylistItem();
    void clearPlaylist();
    void clearAllCache();
    void refreshPlaylistUI(const QString& activePath = QString());
    void savePlaylistToDisk();
    void loadPlaylistFromDisk();
};

static PptControllerWidget* g_dock = nullptr;

struct ppt_source_data {
    obs_source_t* source;
    gs_texture_t* static_texture = nullptr;
    uint32_t static_cx = 1920;
    uint32_t static_cy = 1080;
    gs_texture_t* live_texture = nullptr;
    uint32_t live_cx = 1920;
    uint32_t live_cy = 1080;

    std::vector<std::string> slide_paths;
    std::vector<bool> slide_has_video;
    std::vector<std::vector<IDispatch*>> slide_video_shapes;
    std::mutex paths_mtx;

    std::string current_ppt_file;
    uint64_t last_write_time = 0;
    int current_index = 0;
    bool is_blackout = false;
    bool live_anim_mode = false;
    bool auto_play_video = true;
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

static std::wstring SanitizeFolderName(const std::wstring& name) {
    std::wstring clean = name;
    const std::wstring invalidChars = L"\\/:*?\"<>|";
    for (wchar_t& ch : clean) {
        if (invalidChars.find(ch) != std::wstring::npos || ch == L' ') {
            ch = L'_';
        }
    }
    if (clean.length() > 40) {
        clean = clean.substr(0, 40);
    }
    return clean;
}

static std::wstring GetCacheDirForFile(const std::string& utf8Path, uint64_t modTime) {
    wchar_t tempPath[MAX_PATH];
    GetTempPathW(MAX_PATH, tempPath);

    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, NULL, 0);
    std::wstring wFullPath(wlen > 0 ? wlen - 1 : 0, 0);
    if (wlen > 1) MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, &wFullPath[0], wlen);

    std::wstring baseName = SanitizeFolderName(fs::path(wFullPath).stem().wstring());
    std::size_t pathHash = std::hash<std::string>{}(utf8Path) % 1000000;
    std::wstring folderName = baseName + L"_" + std::to_wstring(pathHash);

    std::wstring cacheDir = std::wstring(tempPath) + L"obs_vmix_ppt_cache\\" + folderName;

    fs::path metaFile = fs::path(cacheDir) / L"meta.txt";
    std::string expectedMeta = std::to_string(modTime);
    if (fs::exists(metaFile)) {
        std::ifstream ifs(metaFile);
        std::string savedMeta;
        std::getline(ifs, savedMeta);
        ifs.close();
        if (savedMeta != expectedMeta) {
            std::error_code ec;
            fs::remove_all(cacheDir, ec);
        }
    }

    fs::create_directories(cacheDir);

    if (!fs::exists(metaFile)) {
        std::ofstream ofs(metaFile, std::ios::binary);
        ofs.write(expectedMeta.data(), expectedMeta.size());
        ofs.close();
    }

    return cacheDir;
}

static std::vector<std::string> LoadCachedSlides(const std::wstring& cacheDir) {
    std::vector<std::string> results;
    if (!fs::exists(fs::path(cacheDir))) return results;

    for (int i = 1; i <= 500; ++i) {
        std::wstring wImg = cacheDir + L"\\Slide" + std::to_wstring(i) + L".PNG";
        if (fs::exists(fs::path(wImg))) {
            int ulen = WideCharToMultiByte(CP_UTF8, 0, wImg.c_str(), -1, NULL, 0, NULL, NULL);
            std::string uImg(ulen - 1, 0);
            WideCharToMultiByte(CP_UTF8, 0, wImg.c_str(), -1, &uImg[0], ulen, NULL, NULL);
            results.push_back(uImg);
        } else {
            break;
        }
    }
    return results;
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

static void ReleaseVideoShapes(ppt_source_data* data) {
    if (!data) return;
    std::lock_guard<std::mutex> lock(data->paths_mtx);
    for (auto& vec : data->slide_video_shapes) {
        for (IDispatch* pShape : vec) {
            if (pShape) pShape->Release();
        }
    }
    data->slide_video_shapes.clear();
}

static void CleanupPowerPointSession(ppt_source_data* data) {
    if (!data) return;
    ReleaseVideoShapes(data);
    if (data->pSlideShowView) { AutoWrap(DISPATCH_METHOD, NULL, data->pSlideShowView, L"Exit", 0); data->pSlideShowView->Release(); data->pSlideShowView = nullptr; }
    if (data->pPres) { AutoWrap(DISPATCH_METHOD, NULL, data->pPres, L"Close", 0); data->pPres->Release(); data->pPres = nullptr; }
    if (data->pApp) { AutoWrap(DISPATCH_METHOD, NULL, data->pApp, L"Quit", 0); data->pApp->Release(); data->pApp = nullptr; }
    data->slideShowHwnd = NULL;
}

// Memanggil Play / Pause / Stop pada shape video di slide aktif lewat SlideShowView.Player
void ppt_video_control(const wchar_t* action) {
    if (!g_activeSource || g_activeSource->is_pdf_file || !g_activeSource->live_anim_mode) return;
    if (!g_activeSource->pSlideShowView) return;

    std::vector<IDispatch*> shapesCopy;
    {
        std::lock_guard<std::mutex> lock(g_activeSource->paths_mtx);
        int idx = g_activeSource->current_index;
        if (idx >= 0 && idx < (int)g_activeSource->slide_video_shapes.size()) {
            shapesCopy = g_activeSource->slide_video_shapes[idx];
        }
    }

    for (IDispatch* pShape : shapesCopy) {
        if (!pShape) continue;
        VARIANT argShape;
        VariantInit(&argShape);
        argShape.vt = VT_DISPATCH;
        argShape.pdispVal = pShape;

        VARIANT vPlayer;
        VariantInit(&vPlayer);
        if (SUCCEEDED(AutoWrap(DISPATCH_METHOD, &vPlayer, g_activeSource->pSlideShowView, L"Player", 1, argShape)) && vPlayer.pdispVal) {
            AutoWrap(DISPATCH_METHOD, NULL, vPlayer.pdispVal, action, 0);
            vPlayer.pdispVal->Release();
        }
    }
}

static void ppt_goto_slide(ppt_source_data* data, int index) {
    if (!data) return;
    std::string targetPath;
    std::vector<std::string> pathsCopy;
    bool hasVideo = false;
    {
        std::lock_guard<std::mutex> lock(data->paths_mtx);
        if (data->slide_paths.empty()) return;
        index = std::clamp(index, 0, (int)data->slide_paths.size() - 1);
        data->current_index = index;
        targetPath = data->slide_paths[index];
        pathsCopy = data->slide_paths;
        if (index < (int)data->slide_has_video.size()) {
            hasVideo = data->slide_has_video[index];
        }
    }

    if (!data->is_pdf_file && data->live_anim_mode && data->pSlideShowView) {
        VARIANT argReset; VariantInit(&argReset); argReset.vt = VT_I4; argReset.lVal = -1;
        VARIANT argSlideNum; VariantInit(&argSlideNum); argSlideNum.vt = VT_I4; argSlideNum.lVal = index + 1;
        AutoWrap(DISPATCH_METHOD, NULL, data->pSlideShowView, L"GotoSlide", 2, argReset, argSlideNum);

        if (hasVideo && data->auto_play_video) {
            // Beri jeda singkat 250ms agar transisi slide selesai sebelum memutar video
            QTimer::singleShot(250, qApp, []() {
                ppt_video_control(L"Play");
            });
        }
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
        g_dock->setVideoBarVisible(hasVideo);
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

    {
        std::lock_guard<std::mutex> lock(data->paths_mtx);
        data->slide_paths.clear();
        data->slide_has_video.clear();
    }
    if (g_dock) QMetaObject::invokeMethod(g_dock, []() { g_dock->clearThumbnails(); g_dock->setVideoBarVisible(false); }, Qt::QueuedConnection);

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
            {
                std::lock_guard<std::mutex> lock(data->paths_mtx);
                data->slide_paths.push_back(uImg);
                data->slide_has_video.push_back(false);
            }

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
            QString fname = QFileInfo(QString::fromStdString(data->current_ppt_file)).fileName();
            QMetaObject::invokeMethod(g_dock, [data, total, fname]() {
                if (g_dock && total > 0) g_dock->setStatusText(QString("Slide %1 dari %2 | %3 | Auto-Sync ON").arg(data->current_index + 1).arg(total).arg(fname));
                else if (g_dock) g_dock->setStatusText("Error: Gagal membaca halaman PDF.");
            }, Qt::QueuedConnection);
        }
    }
}

static std::vector<std::string> LoadPowerPointCom(
    ppt_source_data* data,
    const std::wstring& wFilePath,
    const std::wstring& outDir,
    std::string& outError,
    std::vector<bool>& outHasVideo,
    std::vector<std::vector<IDispatch*>>& outVideoShapes)
{
    std::vector<std::string> results;
    outHasVideo.clear();
    outVideoShapes.clear();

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
                IDispatch* pSlides = vSlides.pdispVal;
                VARIANT vCount; VariantInit(&vCount);
                if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vCount, pSlides, L"Count", 0))) {
                    count = vCount.lVal;
                }

                // Deteksi video di setiap slide (msoMedia = 16, ppMediaTypeMovie = 3)
                outHasVideo.resize(count, false);
                outVideoShapes.resize(count);
                for (int s = 1; s <= count; ++s) {
                    VARIANT argS; VariantInit(&argS); argS.vt = VT_I4; argS.lVal = s;
                    VARIANT vSlide; VariantInit(&vSlide);
                    if (SUCCEEDED(AutoWrap(DISPATCH_METHOD, &vSlide, pSlides, L"Item", 1, argS)) && vSlide.pdispVal) {
                        IDispatch* pSlide = vSlide.pdispVal;
                        VARIANT vShapes; VariantInit(&vShapes);
                        if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vShapes, pSlide, L"Shapes", 0)) && vShapes.pdispVal) {
                            IDispatch* pShapes = vShapes.pdispVal;
                            VARIANT vShapeCount; VariantInit(&vShapeCount);
                            if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vShapeCount, pShapes, L"Count", 0))) {
                                int sc = vShapeCount.lVal;
                                for (int k = 1; k <= sc; ++k) {
                                    VARIANT argK; VariantInit(&argK); argK.vt = VT_I4; argK.lVal = k;
                                    VARIANT vShape; VariantInit(&vShape);
                                    if (SUCCEEDED(AutoWrap(DISPATCH_METHOD, &vShape, pShapes, L"Item", 1, argK)) && vShape.pdispVal) {
                                        IDispatch* pShape = vShape.pdispVal;
                                        VARIANT vType; VariantInit(&vType);
                                        bool isVideo = false;
                                        if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vType, pShape, L"Type", 0)) && vType.lVal == 16) {
                                            VARIANT vMediaType; VariantInit(&vMediaType);
                                            if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vMediaType, pShape, L"MediaType", 0)) && vMediaType.lVal == 3) {
                                                isVideo = true;
                                            }
                                        }
                                        if (isVideo) {
                                            outHasVideo[s - 1] = true;
                                            if (data->live_anim_mode) {
                                                pShape->AddRef();
                                                outVideoShapes[s - 1].push_back(pShape);
                                            }
                                        }
                                        pShape->Release();
                                    }
                                }
                            }
                            pShapes->Release();
                        }
                        pSlide->Release();
                    }
                }
                pSlides->Release();
            }

            // Export PNG ke folder cache jika file Slide1.PNG belum ada
            bool needExport = !fs::exists(fs::path(outDir + L"\\Slide1.PNG"));
            if (needExport) {
                VARIANT aH, aWd, aFl, aP;
                VariantInit(&aH); aH.vt = VT_I4; aH.lVal = 1080;
                VariantInit(&aWd); aWd.vt = VT_I4; aWd.lVal = 1920;
                VariantInit(&aFl); aFl.vt = VT_BSTR; aFl.bstrVal = SysAllocString(L"PNG");
                VariantInit(&aP); aP.vt = VT_BSTR; aP.bstrVal = SysAllocString(outDir.c_str());
                AutoWrap(DISPATCH_METHOD, NULL, data->pPres, L"Export", 4, aH, aWd, aFl, aP);
                SysFreeString(aFl.bstrVal); SysFreeString(aP.bstrVal);
            }

            if (count > 0) {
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
                // Lepas ref shape video jika mode live anim mati
                for (auto& vec : outVideoShapes) {
                    for (IDispatch* pS : vec) if (pS) pS->Release();
                    vec.clear();
                }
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

    if (g_dock) {
        QString qFilePath = QString::fromStdString(data->current_ppt_file);
        QMetaObject::invokeMethod(g_dock, [qFilePath]() {
            if (g_dock) g_dock->addFileToPlaylist(qFilePath, true);
        }, Qt::QueuedConnection);
    }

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

    std::wstring outDir = GetCacheDirForFile(data->current_ppt_file, data->last_write_time);

    // 1. Jika cache sudah ada & Live Animation OFF (atau file PDF), muat instan tanpa convert ulang
    auto cachedPaths = LoadCachedSlides(outDir);
    if (!cachedPaths.empty() && (!data->live_anim_mode || data->is_pdf_file)) {
        CleanupPowerPointSession(data);
        std::vector<bool> emptyVideo(cachedPaths.size(), false);
        {
            std::lock_guard<std::mutex> lock(data->paths_mtx);
            data->slide_paths = cachedPaths;
            data->slide_has_video = emptyVideo;
        }
        if (savedIndex >= (int)cachedPaths.size()) savedIndex = 0;
        ppt_goto_slide(data, savedIndex);
        if (g_dock) {
            QMetaObject::invokeMethod(g_dock, [cachedPaths, emptyVideo, savedIndex]() {
                g_dock->loadThumbnails(cachedPaths, emptyVideo);
                g_dock->setSelectedIndex(savedIndex);
                g_dock->updateDualPreview(cachedPaths, savedIndex);
                g_dock->setVideoBarVisible(false);
            }, Qt::QueuedConnection);
        }
        return;
    }

    // 2. Belum ada di cache atau Live Animation Mode ON -> jalankan proses
    fs::create_directories(outDir);
    if (g_dock) QMetaObject::invokeMethod(g_dock, []() { g_dock->setStatusText("Memuat slide & mendeteksi video..."); }, Qt::QueuedConnection);

    if (data->is_pdf_file) {
        CleanupPowerPointSession(data);
        std::thread([data, wFilePath, outDir, savedIndex, gen]() {
            RenderPdfProgressive(data, wFilePath, outDir, savedIndex, gen);
        }).detach();
        return;
    }

    std::string errMsg;
    std::vector<bool> hasVideo;
    std::vector<std::vector<IDispatch*>> videoShapes;
    auto paths = LoadPowerPointCom(data, wFilePath, outDir, errMsg, hasVideo, videoShapes);
    if (!paths.empty()) {
        {
            std::lock_guard<std::mutex> lock(data->paths_mtx);
            data->slide_paths = paths;
            data->slide_has_video = hasVideo;
            data->slide_video_shapes = std::move(videoShapes);
        }
        if (savedIndex >= (int)paths.size()) savedIndex = 0;
        ppt_goto_slide(data, savedIndex);
        if (g_dock) {
            QMetaObject::invokeMethod(g_dock, [paths, hasVideo, savedIndex]() {
                g_dock->loadThumbnails(paths, hasVideo);
                g_dock->setSelectedIndex(savedIndex);
                g_dock->updateDualPreview(paths, savedIndex);
                bool curHasVid = (savedIndex < (int)hasVideo.size()) ? hasVideo[savedIndex] : false;
                g_dock->setVideoBarVisible(curHasVid);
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

void ppt_switch_file(const std::string& utf8Path) {
    if (!g_activeSource || utf8Path.empty()) return;
    obs_data_t* settings = obs_source_get_settings(g_activeSource->source);
    if (settings) {
        obs_data_set_string(settings, "ppt_file", utf8Path.c_str());
        obs_source_update(g_activeSource->source, settings);
        obs_data_release(settings);
    } else {
        g_activeSource->current_ppt_file = utf8Path;
        PerformPptLoad(g_activeSource, false);
    }
    if (g_dock && g_dock->tabWidget) {
        g_dock->tabWidget->setCurrentIndex(0);
    }
}

void ppt_clear_active_source() {
    g_loadGeneration++;

    std::lock_guard<std::mutex> slock(g_sourcesMtx);
    for (auto* data : g_allSources) {
        CleanupPowerPointSession(data);
        {
            std::lock_guard<std::mutex> plock(data->paths_mtx);
            data->slide_paths.clear();
            data->slide_has_video.clear();
            data->current_index = 0;
        }
        data->current_ppt_file.clear();
        data->last_write_time = 0;

        obs_enter_graphics();
        if (data->static_texture) {
            gs_texture_destroy(data->static_texture);
            data->static_texture = nullptr;
        }
        if (data->live_texture) {
            gs_texture_destroy(data->live_texture);
            data->live_texture = nullptr;
        }
        obs_leave_graphics();
    }

    if (g_dock) {
        g_dock->clearThumbnails();
        g_dock->setVideoBarVisible(false);
        g_dock->activePreviewLabel->clear();
        g_dock->activePreviewLabel->setText("No Slide");
        g_dock->nextPreviewLabel->clear();
        g_dock->nextPreviewLabel->setText("End of Deck");
        g_dock->setStatusText("Belum ada file PPT / PDF dimuat.");
    }
}

static QString GetPlaylistStoragePath() {
    QString configDir = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    QDir().mkpath(configDir);
    return configDir + "/obs-vmix-ppt-playlist.json";
}

PptControllerWidget::PptControllerWidget(QWidget* parent) : QWidget(parent) {
    this->setStyleSheet(
        "QWidget { background-color: #1e2024; color: #e2e8f0; font-family: 'Segoe UI', sans-serif; font-size: 12px; }"
        "QLabel#statusBar { background-color: #272a30; border: 1px solid #3a3f47; border-radius: 4px; padding: 6px 8px; color: #cbd5e1; }"
        "QTabWidget::pane { border: 1px solid #3a3f47; background-color: #1e2024; border-radius: 4px; top: -1px; }"
        "QTabBar::tab { background-color: #272a30; color: #94a3b8; border: 1px solid #3a3f47; padding: 7px 14px; margin-right: 2px; border-top-left-radius: 5px; border-top-right-radius: 5px; font-weight: bold; }"
        "QTabBar::tab:selected { background-color: #1e2024; color: #ffffff; border-bottom-color: #1e2024; }"
        "QTabBar::tab:hover:!selected { background-color: #32363e; color: #e2e8f0; }"
        "QListWidget { background-color: #23262b; border: none; outline: none; padding: 4px; }"
        "QListWidget::item { background-color: #2b2f36; border: 2px solid #3a3f47; border-radius: 6px; padding: 4px; margin: 2px; color: #f8fafc; font-weight: bold; }"
        "QListWidget::item:selected { border: 2px solid #3b82f6; background-color: #1e3a8a; color: #ffffff; }"
        "QListWidget::item:hover:!selected { border: 2px solid #64748b; }"
        "QPushButton { background-color: #363a42; border: 1px solid #4b5563; border-radius: 5px; padding: 7px 10px; font-weight: bold; color: #f1f5f9; }"
        "QPushButton:hover { background-color: #464b55; }"
        "QPushButton:pressed { background-color: #272a30; }"
        "QCheckBox { spacing: 5px; font-weight: bold; color: #cbd5e1; }"
    );

    QVBoxLayout* mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(8, 8, 8, 8);
    mainLayout->setSpacing(8);

    // 1. Dual Preview (ACTIVE & NEXT)
    QHBoxLayout* dualPreviewLayout = new QHBoxLayout();
    dualPreviewLayout->setSpacing(10);

    QVBoxLayout* activeCol = new QVBoxLayout();
    activeCol->setSpacing(4);
    QLabel* activeTitle = new QLabel("ACTIVE (LIVE)");
    activeTitle->setAlignment(Qt::AlignCenter);
    activeTitle->setStyleSheet("font-weight: bold; color: #ef4444; font-size: 11px; letter-spacing: 0.5px;");
    activePreviewLabel = new QLabel("No Slide");
    activePreviewLabel->setFixedSize(192, 108);
    activePreviewLabel->setAlignment(Qt::AlignCenter);
    activePreviewLabel->setStyleSheet("background-color: #111317; border: 2px solid #ef4444; border-radius: 4px; color: #94a3b8;");
    activeCol->addWidget(activeTitle);
    activeCol->addWidget(activePreviewLabel, 0, Qt::AlignCenter);

    QVBoxLayout* nextCol = new QVBoxLayout();
    nextCol->setSpacing(4);
    QLabel* nextTitle = new QLabel("NEXT SLIDE (PREVIEW)");
    nextTitle->setAlignment(Qt::AlignCenter);
    nextTitle->setStyleSheet("font-weight: bold; color: #22c55e; font-size: 11px; letter-spacing: 0.5px;");
    nextPreviewLabel = new QLabel("End of Deck");
    nextPreviewLabel->setFixedSize(192, 108);
    nextPreviewLabel->setAlignment(Qt::AlignCenter);
    nextPreviewLabel->setStyleSheet("background-color: #111317; border: 2px solid #22c55e; border-radius: 4px; color: #94a3b8;");
    nextCol->addWidget(nextTitle);
    nextCol->addWidget(nextPreviewLabel, 0, Qt::AlignCenter);

    dualPreviewLayout->addLayout(activeCol);
    dualPreviewLayout->addLayout(nextCol);

    // 2. Status Bar Berbingkai
    statusLabel = new QLabel("Belum ada file PPT / PDF dimuat.");
    statusLabel->setObjectName("statusBar");

    // 3. Bar Kontrol Video (otomatis tampil hanya di slide bervideo)
    videoControlBar = new QWidget();
    videoControlBar->setStyleSheet("background-color: #1e293b; border: 1px solid #3b82f6; border-radius: 5px;");
    QHBoxLayout* videoBarLayout = new QHBoxLayout(videoControlBar);
    videoBarLayout->setContentsMargins(8, 5, 8, 5);
    videoBarLayout->setSpacing(6);

    QLabel* vidLabel = new QLabel("VIDEO:");
    vidLabel->setStyleSheet("border: none; color: #60a5fa; font-weight: bold; font-size: 11px;");
    btnVideoPlay = new QPushButton("Play");
    btnVideoPause = new QPushButton("Pause");
    btnVideoStop = new QPushButton("Stop");
    chkAutoPlayVideo = new QCheckBox("Auto-Play");
    chkAutoPlayVideo->setChecked(true);
    chkAutoPlayVideo->setStyleSheet("border: none;");

    btnVideoPlay->setStyleSheet("background-color: #14532d; border: 1px solid #22c55e; color: #4ade80; padding: 4px 10px;");
    btnVideoPause->setStyleSheet("background-color: #422006; border: 1px solid #eab308; color: #fde047; padding: 4px 10px;");
    btnVideoStop->setStyleSheet("background-color: #450a0a; border: 1px solid #ef4444; color: #f87171; padding: 4px 10px;");

    videoBarLayout->addWidget(vidLabel);
    videoBarLayout->addWidget(btnVideoPlay);
    videoBarLayout->addWidget(btnVideoPause);
    videoBarLayout->addWidget(btnVideoStop);
    videoBarLayout->addStretch();
    videoBarLayout->addWidget(chkAutoPlayVideo);
    videoControlBar->setVisible(false);

    // 4. Tab Widget (Slides Grid | Playlist / Decks)
    tabWidget = new QTabWidget();

    QWidget* slidesTab = new QWidget();
    QVBoxLayout* slidesTabLayout = new QVBoxLayout(slidesTab);
    slidesTabLayout->setContentsMargins(4, 4, 4, 4);

    thumbnailList = new QListWidget();
    thumbnailList->setViewMode(QListView::IconMode);
    thumbnailList->setIconSize(QSize(160, 90));
    thumbnailList->setResizeMode(QListView::Adjust);
    thumbnailList->setSpacing(6);
    slidesTabLayout->addWidget(thumbnailList);

    QWidget* playlistTab = new QWidget();
    QVBoxLayout* playlistTabLayout = new QVBoxLayout(playlistTab);
    playlistTabLayout->setContentsMargins(6, 6, 6, 6);
    playlistTabLayout->setSpacing(6);

    QLabel* playlistHint = new QLabel("Klik 2x file di bawah untuk langsung tampilkan ke OBS:");
    playlistHint->setStyleSheet("color: #94a3b8; font-size: 11px;");

    playlistWidget = new QListWidget();
    playlistWidget->setAlternatingRowColors(false);

    QHBoxLayout* playlistBtnRow = new QHBoxLayout();
    playlistBtnRow->setSpacing(6);
    QPushButton* btnAddFiles = new QPushButton("+ Tambah File");
    QPushButton* btnDeleteFile = new QPushButton("Delete");
    QPushButton* btnClearList = new QPushButton("Clear List");
    QPushButton* btnClearCache = new QPushButton("Clear Cache");
    btnAddFiles->setStyleSheet("background-color: #14532d; border: 1px solid #22c55e; color: #4ade80;");
    btnClearList->setStyleSheet("background-color: #450a0a; border: 1px solid #ef4444; color: #f87171;");
    btnClearCache->setStyleSheet("background-color: #431407; border: 1px solid #f97316; color: #fdba74;");

    playlistBtnRow->addWidget(btnAddFiles);
    playlistBtnRow->addWidget(btnDeleteFile);
    playlistBtnRow->addWidget(btnClearList);
    playlistBtnRow->addWidget(btnClearCache);

    playlistTabLayout->addWidget(playlistHint);
    playlistTabLayout->addWidget(playlistWidget);
    playlistTabLayout->addLayout(playlistBtnRow);

    tabWidget->addTab(slidesTab, "Slides Grid");
    tabWidget->addTab(playlistTab, "Playlist / Decks (0)");

    qApp->installEventFilter(this);
    thumbnailList->installEventFilter(this);

    // 5. Tombol Kontrol Bawah
    QHBoxLayout* btnLayout = new QHBoxLayout();
    btnLayout->setSpacing(6);
    QPushButton* btnPrev = new QPushButton("Prev");
    QPushButton* btnNext = new QPushButton("Next");
    btnReload = new QPushButton("Reload");
    btnBlackout = new QPushButton("Blackout");
    btnBlackout->setCheckable(true);
    btnPointer = new QPushButton("Pointer: ON");
    btnPointer->setCheckable(true);
    btnPointer->setChecked(true);
    btnPointer->setStyleSheet("background-color: #14532d; border: 1px solid #22c55e; color: #4ade80;");

    btnLayout->addWidget(btnPrev);
    btnLayout->addWidget(btnNext);
    btnLayout->addWidget(btnReload);
    btnLayout->addWidget(btnBlackout);
    btnLayout->addWidget(btnPointer);

    mainLayout->addLayout(dualPreviewLayout);
    mainLayout->addWidget(statusLabel);
    mainLayout->addWidget(videoControlBar);
    mainLayout->addWidget(tabWidget);
    mainLayout->addLayout(btnLayout);

    loadPlaylistFromDisk();

    connect(thumbnailList, &QListWidget::currentRowChanged, [](int row) {
        if (g_activeSource && row >= 0) ppt_goto_slide(g_activeSource, row);
    });
    connect(btnNext, &QPushButton::clicked, []() { ppt_next_slide(); });
    connect(btnPrev, &QPushButton::clicked, []() { ppt_prev_slide(); });
    connect(btnReload, &QPushButton::clicked, []() { ppt_reload_current(); });
    connect(btnBlackout, &QPushButton::toggled, [this](bool checked) {
        if (g_activeSource) g_activeSource->is_blackout = checked;
        btnBlackout->setStyleSheet(checked
            ? "background-color: #7f1d1d; border: 1px solid #ef4444; color: #ffffff;"
            : "");
    });
    connect(btnPointer, &QPushButton::toggled, [this](bool checked) {
        g_pointerEnabled = checked;
        btnPointer->setText(checked ? "Pointer: ON" : "Pointer: OFF");
        btnPointer->setStyleSheet(checked
            ? "background-color: #14532d; border: 1px solid #22c55e; color: #4ade80;"
            : "background-color: #363a42; border: 1px solid #4b5563; color: #94a3b8;");
    });

    // Koneksi Bar Kontrol Video
    connect(btnVideoPlay, &QPushButton::clicked, []() { ppt_video_control(L"Play"); });
    connect(btnVideoPause, &QPushButton::clicked, []() { ppt_video_control(L"Pause"); });
    connect(btnVideoStop, &QPushButton::clicked, []() { ppt_video_control(L"Stop"); });
    connect(chkAutoPlayVideo, &QCheckBox::toggled, [](bool checked) {
        if (g_activeSource) {
            g_activeSource->auto_play_video = checked;
            obs_data_t* settings = obs_source_get_settings(g_activeSource->source);
            if (settings) {
                obs_data_set_bool(settings, "auto_play_video", checked);
                obs_data_release(settings);
            }
        }
    });

    connect(btnAddFiles, &QPushButton::clicked, [this]() {
        QStringList files = QFileDialog::getOpenFileNames(
            this,
            "Pilih Beberapa File Presentasi (PPT / PPTX / PDF)",
            QString(),
            "Presentation Files (*.pptx *.ppt *.pdf)"
        );
        if (!files.isEmpty()) {
            for (const QString& f : files) {
                addFileToPlaylist(f, false);
            }
            savePlaylistToDisk();
            if (g_activeSource && g_activeSource->current_ppt_file.empty()) {
                ppt_switch_file(files.first().toStdString());
            }
        }
    });

    connect(btnDeleteFile, &QPushButton::clicked, [this]() { removeSelectedPlaylistItem(); });
    connect(btnClearList, &QPushButton::clicked, [this]() { clearPlaylist(); });
    connect(btnClearCache, &QPushButton::clicked, [this]() { clearAllCache(); });

    connect(playlistWidget, &QListWidget::itemDoubleClicked, [this](QListWidgetItem* item) {
        if (!item) return;
        QString path = item->data(Qt::UserRole).toString();
        if (!path.isEmpty()) {
            ppt_switch_file(path.toStdString());
        }
    });
}

void PptControllerWidget::setVideoBarVisible(bool visible) {
    if (videoControlBar) {
        videoControlBar->setVisible(visible);
    }
}

void PptControllerWidget::setAutoPlayChecked(bool checked) {
    if (chkAutoPlayVideo) {
        chkAutoPlayVideo->blockSignals(true);
        chkAutoPlayVideo->setChecked(checked);
        chkAutoPlayVideo->blockSignals(false);
    }
}

void PptControllerWidget::addFileToPlaylist(const QString& filePath, bool autoSave) {
    QString normPath = QDir::fromNativeSeparators(filePath.trimmed());
    if (normPath.isEmpty()) return;

    bool exists = false;
    for (const QString& existing : savedPlaylist) {
        if (existing.compare(normPath, Qt::CaseInsensitive) == 0) {
            exists = true;
            break;
        }
    }
    if (!exists) {
        savedPlaylist.append(normPath);
        if (autoSave) savePlaylistToDisk();
    }
    refreshPlaylistUI(normPath);
}

void PptControllerWidget::removeSelectedPlaylistItem() {
    int row = playlistWidget->currentRow();
    if (row < 0 || row >= savedPlaylist.size()) return;
    savedPlaylist.removeAt(row);
    savePlaylistToDisk();
    QString curActive = g_activeSource ? QString::fromStdString(g_activeSource->current_ppt_file) : QString();
    refreshPlaylistUI(curActive);
}

void PptControllerWidget::clearPlaylist() {
    savedPlaylist.clear();
    savePlaylistToDisk();
    ppt_clear_active_source();
    refreshPlaylistUI();
}

void PptControllerWidget::clearAllCache() {
    ppt_clear_active_source();

    wchar_t tempPath[MAX_PATH];
    GetTempPathW(MAX_PATH, tempPath);
    fs::path rootCacheDir = fs::path(tempPath) / L"obs_vmix_ppt_cache";

    std::error_code ec;
    if (fs::exists(rootCacheDir, ec)) {
        fs::remove_all(rootCacheDir, ec);
    }

    if (!ec) {
        setStatusText("Semua cache slide berhasil dibersihkan.");
    } else {
        setStatusText("Sebagian cache tidak dapat dihapus (sedang dipakai).");
    }
}

void PptControllerWidget::refreshPlaylistUI(const QString& activePath) {
    playlistWidget->clear();
    QString normActive = QDir::fromNativeSeparators(activePath);
    for (int i = 0; i < savedPlaylist.size(); ++i) {
        const QString& p = savedPlaylist[i];
        QFileInfo fi(p);
        QString extTag = fi.suffix().toUpper();
        bool isCurrent = (!normActive.isEmpty() && p.compare(normActive, Qt::CaseInsensitive) == 0);
        QString label = QString("%1. [%2] %3%4")
                            .arg(i + 1)
                            .arg(extTag)
                            .arg(fi.fileName())
                            .arg(isCurrent ? "   (AKTIF)" : "");
        QListWidgetItem* item = new QListWidgetItem(label);
        item->setData(Qt::UserRole, p);
        item->setToolTip(p);
        if (isCurrent) {
            item->setForeground(QColor("#4ade80"));
        }
        playlistWidget->addItem(item);
    }
    tabWidget->setTabText(1, QString("Playlist / Decks (%1)").arg(savedPlaylist.size()));
}

void PptControllerWidget::savePlaylistToDisk() {
    QJsonArray arr;
    for (const QString& p : savedPlaylist) {
        arr.append(p);
    }
    QJsonObject root;
    root["playlist"] = arr;
    QFile file(GetPlaylistStoragePath());
    if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
        file.close();
    }
}

void PptControllerWidget::loadPlaylistFromDisk() {
    QFile file(GetPlaylistStoragePath());
    if (!file.open(QIODevice::ReadOnly)) {
        refreshPlaylistUI();
        return;
    }
    QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    file.close();
    if (doc.isObject()) {
        QJsonArray arr = doc.object().value("playlist").toArray();
        savedPlaylist.clear();
        for (const QJsonValue& val : arr) {
            QString p = val.toString();
            if (!p.isEmpty() && QFileInfo::exists(p)) {
                savedPlaylist.append(p);
            }
        }
    }
    refreshPlaylistUI();
}

bool PptControllerWidget::eventFilter(QObject* watched, QEvent* event) {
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
    return QWidget::eventFilter(watched, event);
}

void PptControllerWidget::setStatusText(const QString& text) { statusLabel->setText(text); }
void PptControllerWidget::clearThumbnails() { thumbnailList->clear(); }

void PptControllerWidget::appendThumbnail(const std::string& imagePath, int index) {
    QPixmap pix = LoadScaledPixmapFast(imagePath, 160, 90);
    thumbnailList->addItem(new QListWidgetItem(QIcon(pix), QString("Slide %1").arg(index + 1)));
    statusLabel->setText(QString("Memuat halaman... (%1 slide siap)").arg(thumbnailList->count()));
}

void PptControllerWidget::updateDualPreview(const std::vector<std::string>& imagePaths, int currentIndex) {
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

void PptControllerWidget::loadThumbnails(const std::vector<std::string>& imagePaths, const std::vector<bool>& hasVideo) {
    thumbnailList->clear();
    for (size_t i = 0; i < imagePaths.size(); ++i) {
        QPixmap pix = LoadScaledPixmapFast(imagePaths[i], 160, 90);
        bool vid = (i < hasVideo.size()) ? hasVideo[i] : false;
        QString label = vid ? QString("Slide %1 [VID]").arg(i + 1) : QString("Slide %1").arg(i + 1);
        thumbnailList->addItem(new QListWidgetItem(QIcon(pix), label));
    }
    QString fname = g_activeSource ? QFileInfo(QString::fromStdString(g_activeSource->current_ppt_file)).fileName() : "";
    statusLabel->setText(QString("Slide 1 dari %1 | %2 | Auto-Sync ON").arg(imagePaths.size()).arg(fname));
}

void PptControllerWidget::setSelectedIndex(int index) {
    thumbnailList->blockSignals(true);
    thumbnailList->setCurrentRow(index);
    thumbnailList->blockSignals(false);
    QString fname = g_activeSource ? QFileInfo(QString::fromStdString(g_activeSource->current_ppt_file)).fileName() : "";
    statusLabel->setText(QString("Slide %1 dari %2 | %3 | Auto-Sync ON").arg(index + 1).arg(thumbnailList->count()).arg(fname));
}

static const char* ppt_get_name(void* unused) { UNUSED_PARAMETER(unused); return "PowerPoint / PDF Presentation (vMix Style)"; }

static void ppt_update(void* data_ptr, obs_data_t* settings) {
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    const char* file = obs_data_get_string(settings, "ppt_file");
    bool animMode = obs_data_get_bool(settings, "live_anim_mode");
    bool autoPlay = obs_data_get_bool(settings, "auto_play_video");

    bool fileChanged = (file && *file && data->current_ppt_file != file);
    bool modeChanged = (data->live_anim_mode != animMode);
    data->live_anim_mode = animMode;
    data->auto_play_video = autoPlay;

    if (g_dock && g_activeSource == data) {
        g_dock->setAutoPlayChecked(autoPlay);
    }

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

static void ppt_defaults(obs_data_t* settings) {
    obs_data_set_default_bool(settings, "live_anim_mode", false);
    obs_data_set_default_bool(settings, "auto_play_video", true);
}

static obs_properties_t* ppt_properties(void* unused) {
    UNUSED_PARAMETER(unused);
    obs_properties_t* props = obs_properties_create();
    obs_properties_add_path(props, "ppt_file", "File Presentasi (.pptx / .ppt / .pdf)", OBS_PATH_FILE, "Presentation Files (*.pptx *.ppt *.pdf)", NULL);
    obs_properties_add_bool(props, "live_anim_mode", "Live Animation & Video Mode (Khusus .pptx/.ppt beranimasi atau video)");
    obs_properties_add_bool(props, "auto_play_video", "Auto-Play Video saat berpindah ke slide bervideo");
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
        g_dock = new PptControllerWidget(mainWin);
        obs_frontend_add_dock_by_id("vmix_ppt_dock", "PPT & PDF Controller v1.3 (vMix Style)", g_dock);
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
