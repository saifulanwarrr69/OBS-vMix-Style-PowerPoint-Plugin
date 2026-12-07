#include <obs-module.h>
#include <obs-frontend-api.h>
#include <graphics/image-file.h>
#include <util/platform.h>

#include <QDockWidget>
#include <QListWidget>
#include <QPushButton>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QGroupBox>
#include <QLabel>
#include <QMainWindow>
#include <QTimer>
#include <QIcon>
#include <QPixmap>
#include <QApplication>
#include <QFileInfo>
#include <QDateTime>

#include <windows.h>
#include <oleauto.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Data.Pdf.h>

#include <string>
#include <vector>
#include <filesystem>
#include <algorithm>
#include <mutex>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-vmix-ppt", "en-US")

namespace fs = std::filesystem;

struct ppt_source_data;
static ppt_source_data* g_activeSource = nullptr;
static HHOOK g_keyboardHook = NULL;
static bool g_pointerEnabled = true;

void ppt_next_slide();
void ppt_prev_slide();
void ppt_reload_current();

LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && g_pointerEnabled && wParam == WM_KEYDOWN) {
        KBDLLHOOKSTRUCT* pKey = (KBDLLHOOKSTRUCT*)lParam;
        if (pKey->vkCode == VK_NEXT || pKey->vkCode == VK_RIGHT) {
            QMetaObject::invokeMethod(qApp, []() { ppt_next_slide(); }, Qt::QueuedConnection);
            return 1;
        } else if (pKey->vkCode == VK_PRIOR || pKey->vkCode == VK_LEFT) {
            QMetaObject::invokeMethod(qApp, []() { ppt_prev_slide(); }, Qt::QueuedConnection);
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
    void loadThumbnails(const std::vector<std::string>& imagePaths);
    void updateDualPreview(const std::vector<std::string>& imagePaths, int currentIndex);
    void setSelectedIndex(int index);
    void setStatusText(const QString& text);
};

static PptControllerDock* g_dock = nullptr;

struct ppt_source_data {
    obs_source_t* source;
    gs_image_file_t current_image;
    gs_texture_t* live_texture = nullptr;
    uint32_t live_cx = 1920;
    uint32_t live_cy = 1080;

    std::vector<std::string> slide_paths;
    std::string current_ppt_file;
    qint64 last_modified_ms = 0;
    int current_index = 0;
    bool is_blackout = false;
    bool live_anim_mode = true;
    bool is_pdf_file = false;

    HWND slideShowHwnd = NULL;
    IDispatch* pApp = nullptr;
    IDispatch* pPres = nullptr;
    IDispatch* pSlideShowView = nullptr;
    std::mutex mtx;
};

static HRESULT AutoWrap(int autoType, VARIANT* pvResult, IDispatch* pDisp, LPCOLESTR ptName, int cArgs...) {
    if (!pDisp) return E_INVALIDARG;
    va_list marker;
    va_start(marker, cArgs);

    DISPPARAMS dp = { NULL, NULL, 0, 0 };
    DISPID dispidNamed = DISPID_PROPERTYPUT;
    DISPID dispID;

    HRESULT hr = pDisp->GetIDsOfNames(IID_NULL, (LPOLESTR*)&ptName, 1, LOCALE_USER_DEFAULT, &dispID);
    if (FAILED(hr)) {
        va_end(marker);
        return hr;
    }

    VARIANT* pArgs = new VARIANT[cArgs + 1];
    for (int i = 0; i < cArgs; i++) {
        pArgs[i] = va_arg(marker, VARIANT);
    }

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
    if (data->pSlideShowView) {
        AutoWrap(DISPATCH_METHOD, NULL, data->pSlideShowView, L"Exit", 0);
        data->pSlideShowView->Release();
        data->pSlideShowView = nullptr;
    }
    if (data->pPres) {
        AutoWrap(DISPATCH_METHOD, NULL, data->pPres, L"Close", 0);
        data->pPres->Release();
        data->pPres = nullptr;
    }
    if (data->pApp) {
        AutoWrap(DISPATCH_METHOD, NULL, data->pApp, L"Quit", 0);
        data->pApp->Release();
        data->pApp = nullptr;
    }
    data->slideShowHwnd = NULL;
}

// Render file PDF native menggunakan Windows.Data.Pdf (tanpa butuh MS Office/library eksternal)
static std::vector<std::string> RenderPdfToPng(const std::wstring& wPdfPath, const std::wstring& outDir, std::string& outError) {
    std::vector<std::string> results;
    try {
        winrt::init_apartment(winrt::apartment_type::single_threaded);
    } catch (...) {
        // Apartment sudah terinisialisasi di thread ini
    }

    try {
        using namespace winrt::Windows::Storage;
        using namespace winrt::Windows::Data::Pdf;

        auto file = StorageFile::GetFileFromPathAsync(wPdfPath).get();
        auto pdfDoc = PdfDocument::LoadFromFileAsync(file).get();
        auto outFolder = StorageFolder::GetFolderFromPathAsync(outDir).get();

        uint32_t pageCount = pdfDoc.PageCount();
        for (uint32_t i = 0; i < pageCount; ++i) {
            auto page = pdfDoc.GetPage(i);
            auto size = page.Size();
            PdfPageRenderOptions options;
            options.DestinationWidth(1920);
            if (size.Width > 0.0f) {
                options.DestinationHeight(static_cast<uint32_t>(1920.0f * (size.Height / size.Width)));
            }

            std::wstring fileName = L"Slide" + std::to_wstring(i + 1) + L".png";
            auto outFile = outFolder.CreateFileAsync(fileName, CreationCollisionOption::ReplaceExisting).get();
            auto stream = outFile.OpenAsync(FileAccessMode::ReadWrite).get();
            page.RenderToStreamAsync(stream, options).get();
            stream.FlushAsync().get();
            stream.Close();
            page.Close();

            std::wstring fullImgPath = outDir + L"\\" + fileName;
            int ulen = WideCharToMultiByte(CP_UTF8, 0, fullImgPath.c_str(), -1, NULL, 0, NULL, NULL);
            std::string uImg(ulen - 1, 0);
            WideCharToMultiByte(CP_UTF8, 0, fullImgPath.c_str(), -1, &uImg[0], ulen, NULL, NULL);
            results.push_back(uImg);
        }
    } catch (const winrt::hresult_error& ex) {
        std::wstring wMsg = ex.message().c_str();
        int ulen = WideCharToMultiByte(CP_UTF8, 0, wMsg.c_str(), -1, NULL, 0, NULL, NULL);
        std::string uMsg(ulen - 1, 0);
        WideCharToMultiByte(CP_UTF8, 0, wMsg.c_str(), -1, &uMsg[0], ulen, NULL, NULL);
        outError = "Gagal merender PDF: " + uMsg;
    } catch (...) {
        outError = "Terjadi kesalahan saat membaca file PDF.";
    }

    return results;
}

static std::vector<std::string> LoadAndStartLivePpt(ppt_source_data* data, const std::string& utf8FilePath, std::string& outError) {
    std::vector<std::string> results;
    if (utf8FilePath.empty()) {
        outError = "Path file kosong.";
        return results;
    }

    std::string winPathStr = utf8FilePath;
    std::replace(winPathStr.begin(), winPathStr.end(), '/', '\\');

    int wlen = MultiByteToWideChar(CP_UTF8, 0, winPathStr.c_str(), -1, NULL, 0);
    std::wstring wFilePath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, winPathStr.c_str(), -1, &wFilePath[0], wlen);

    fs::path fsFile(wFilePath);
    if (!fs::exists(fsFile)) {
        outError = "File tidak ditemukan di disk.";
        return results;
    }

    CleanupPowerPointSession(data);

    wchar_t tempPath[MAX_PATH];
    GetTempPathW(MAX_PATH, tempPath);
    std::wstring outDir = std::wstring(tempPath) + L"obs_vmix_ppt_" + std::to_wstring(GetTickCount64());
    fs::create_directories(outDir);

    // Deteksi ekstensi file (.pdf vs .ppt/.pptx)
    std::wstring ext = fsFile.extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
    if (ext == L".pdf") {
        data->is_pdf_file = true;
        return RenderPdfToPng(wFilePath, outDir, outError);
    }

    data->is_pdf_file = false;
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    CLSID clsid;
    if (FAILED(CLSIDFromProgID(L"PowerPoint.Application", &clsid)) ||
        FAILED(CoCreateInstance(clsid, NULL, CLSCTX_LOCAL_SERVER, IID_IDispatch, (void**)&data->pApp)) || !data->pApp) {
        outError = "Gagal menjalankan PowerPoint Desktop.";
        return results;
    }

    VARIANT argVisible; VariantInit(&argVisible); argVisible.vt = VT_I4; argVisible.lVal = -1;
    AutoWrap(DISPATCH_PROPERTYPUT, NULL, data->pApp, L"Visible", 1, argVisible);

    VARIANT argWinState; VariantInit(&argWinState); argWinState.vt = VT_I4; argWinState.lVal = 2; // Minimized
    AutoWrap(DISPATCH_PROPERTYPUT, NULL, data->pApp, L"WindowState", 1, argWinState);

    VARIANT vPresSet; VariantInit(&vPresSet);
    if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vPresSet, data->pApp, L"Presentations", 0)) && vPresSet.pdispVal) {
        IDispatch* pPresSet = vPresSet.pdispVal;

        VARIANT argWithWindow, argUntitled, argReadOnly, argFileName, vPres;
        VariantInit(&argWithWindow); argWithWindow.vt = VT_I4; argWithWindow.lVal = -1;
        VariantInit(&argUntitled);   argUntitled.vt = VT_I4;   argUntitled.lVal = 0;
        VariantInit(&argReadOnly);   argReadOnly.vt = VT_I4;   argReadOnly.lVal = -1;
        VariantInit(&argFileName);   argFileName.vt = VT_BSTR; argFileName.bstrVal = SysAllocString(wFilePath.c_str());
        VariantInit(&vPres);

        if (SUCCEEDED(AutoWrap(DISPATCH_METHOD, &vPres, pPresSet, L"Open", 4, argWithWindow, argUntitled, argReadOnly, argFileName)) && vPres.pdispVal) {
            data->pPres = vPres.pdispVal;

            int count = 0;
            VARIANT vSlides; VariantInit(&vSlides);
            if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vSlides, data->pPres, L"Slides", 0)) && vSlides.pdispVal) {
                VARIANT vCount; VariantInit(&vCount);
                if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vCount, vSlides.pdispVal, L"Count", 0))) {
                    count = vCount.lVal;
                }
                vSlides.pdispVal->Release();
            }

            // Export PNG untuk thumbnail dock & fallback warna akurat
            VARIANT argHeight, argWidth, argFilter, argPath;
            VariantInit(&argHeight); argHeight.vt = VT_I4;   argHeight.lVal = 1080;
            VariantInit(&argWidth);  argWidth.vt = VT_I4;    argWidth.lVal = 1920;
            VariantInit(&argFilter); argFilter.vt = VT_BSTR; argFilter.bstrVal = SysAllocString(L"PNG");
            VariantInit(&argPath);   argPath.vt = VT_BSTR;   argPath.bstrVal = SysAllocString(outDir.c_str());

            HRESULT hr = AutoWrap(DISPATCH_METHOD, NULL, data->pPres, L"Export", 4, argHeight, argWidth, argFilter, argPath);
            SysFreeString(argFilter.bstrVal);
            SysFreeString(argPath.bstrVal);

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

            // Jalankan SlideShowSettings.Run() jika mode animasi aktif
            if (data->live_anim_mode) {
                VARIANT vSSSettings; VariantInit(&vSSSettings);
                if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vSSSettings, data->pPres, L"SlideShowSettings", 0)) && vSSSettings.pdispVal) {
                    VARIANT argShowType; VariantInit(&argShowType); argShowType.vt = VT_I4; argShowType.lVal = 2; // ppShowTypeWindow
                    AutoWrap(DISPATCH_PROPERTYPUT, NULL, vSSSettings.pdispVal, L"ShowType", 1, argShowType);

                    VARIANT vSSWin; VariantInit(&vSSWin);
                    if (SUCCEEDED(AutoWrap(DISPATCH_METHOD, &vSSWin, vSSSettings.pdispVal, L"Run", 0)) && vSSWin.pdispVal) {
                        VARIANT vHwnd; VariantInit(&vHwnd);
                        if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vHwnd, vSSWin.pdispVal, L"HWND", 0))) {
                            data->slideShowHwnd = (HWND)(INT_PTR)vHwnd.lVal;
                            SetWindowPos(data->slideShowHwnd, HWND_BOTTOM, -32000, -32000, 1920, 1080, SWP_NOACTIVATE);
                        }
                        VARIANT vView; VariantInit(&vView);
                        if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vView, vSSWin.pdispVal, L"View", 0)) && vView.pdispVal) {
                            data->pSlideShowView = vView.pdispVal;
                        }
                        vSSWin.pdispVal->Release();
                    }
                    vSSSettings.pdispVal->Release();
                }
            } else {
                // Jika mode animasi dimatikan, tutup PowerPoint segera agar hemat RAM
                CleanupPowerPointSession(data);
            }
        } else {
            outError = "PowerPoint gagal membuka file.";
        }

        SysFreeString(argFileName.bstrVal);
        pPresSet->Release();
    }

    return results;
}

static void ppt_goto_slide(ppt_source_data* data, int index) {
    if (!data || data->slide_paths.empty()) return;
    if (index < 0) index = 0;
    if (index >= (int)data->slide_paths.size()) index = (int)data->slide_paths.size() - 1;

    data->current_index = index;

    if (!data->is_pdf_file && data->pSlideShowView) {
        VARIANT argSlideNum; VariantInit(&argSlideNum); argSlideNum.vt = VT_I4; argSlideNum.lVal = index + 1;
        AutoWrap(DISPATCH_METHOD, NULL, data->pSlideShowView, L"GotoSlide", 1, argSlideNum);
    }

    obs_enter_graphics();
    gs_image_file_free(&data->current_image);
    gs_image_file_init(&data->current_image, data->slide_paths[index].c_str());
    gs_image_file_init_texture(&data->current_image);
    obs_leave_graphics();

    if (g_dock && g_activeSource == data) {
        g_dock->setSelectedIndex(index);
        g_dock->updateDualPreview(data->slide_paths, index);
    }
}

void ppt_next_slide() {
    if (!g_activeSource || g_activeSource->slide_paths.empty()) return;
    if (!g_activeSource->is_pdf_file && g_activeSource->live_anim_mode && g_activeSource->pSlideShowView) {
        AutoWrap(DISPATCH_METHOD, NULL, g_activeSource->pSlideShowView, L"Next", 0);
        VARIANT vCurPos; VariantInit(&vCurPos);
        if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vCurPos, g_activeSource->pSlideShowView, L"CurrentShowPosition", 0))) {
            int pos = vCurPos.lVal - 1;
            if (pos >= 0 && pos < (int)g_activeSource->slide_paths.size()) {
                g_activeSource->current_index = pos;
                if (g_dock) {
                    g_dock->setSelectedIndex(pos);
                    g_dock->updateDualPreview(g_activeSource->slide_paths, pos);
                }
            }
        }
    } else {
        int next = g_activeSource->current_index + 1;
        if (next < (int)g_activeSource->slide_paths.size()) {
            ppt_goto_slide(g_activeSource, next);
        }
    }
}

void ppt_prev_slide() {
    if (!g_activeSource || g_activeSource->slide_paths.empty()) return;
    if (!g_activeSource->is_pdf_file && g_activeSource->live_anim_mode && g_activeSource->pSlideShowView) {
        AutoWrap(DISPATCH_METHOD, NULL, g_activeSource->pSlideShowView, L"Previous", 0);
        VARIANT vCurPos; VariantInit(&vCurPos);
        if (SUCCEEDED(AutoWrap(DISPATCH_PROPERTYGET, &vCurPos, g_activeSource->pSlideShowView, L"CurrentShowPosition", 0))) {
            int pos = vCurPos.lVal - 1;
            if (pos >= 0 && pos < (int)g_activeSource->slide_paths.size()) {
                g_activeSource->current_index = pos;
                if (g_dock) {
                    g_dock->setSelectedIndex(pos);
                    g_dock->updateDualPreview(g_activeSource->slide_paths, pos);
                }
            }
        }
    } else {
        int prev = g_activeSource->current_index - 1;
        if (prev >= 0) {
            ppt_goto_slide(g_activeSource, prev);
        }
    }
}

static void PerformPptLoad(ppt_source_data* data, bool preserveSlideIndex) {
    if (!data || data->current_ppt_file.empty()) return;

    int savedIndex = preserveSlideIndex ? data->current_index : 0;
    if (g_dock) {
        QMetaObject::invokeMethod(g_dock, []() {
            g_dock->setStatusText("Memuat & merender presentasi...");
        }, Qt::QueuedConnection);
    }

    std::string errMsg;
    auto paths = LoadAndStartLivePpt(data, data->current_ppt_file, errMsg);
    if (!paths.empty()) {
        data->slide_paths = paths;
        QFileInfo fi(QString::fromStdString(data->current_ppt_file));
        data->last_modified_ms = fi.lastModified().toMSecsSinceEpoch();

        if (savedIndex >= (int)data->slide_paths.size()) savedIndex = 0;
        ppt_goto_slide(data, savedIndex);

        if (g_dock) {
            QMetaObject::invokeMethod(g_dock, [data, savedIndex]() {
                g_dock->loadThumbnails(data->slide_paths);
                g_dock->setSelectedIndex(savedIndex);
                g_dock->updateDualPreview(data->slide_paths, savedIndex);
            }, Qt::QueuedConnection);
        }
    } else {
        blog(LOG_ERROR, "[obs-vmix-ppt] %s", errMsg.c_str());
        if (g_dock) {
            QString qErr = QString::fromStdString(errMsg);
            QMetaObject::invokeMethod(g_dock, [qErr]() {
                g_dock->setStatusText("Error: " + qErr);
            }, Qt::QueuedConnection);
        }
    }
}

void ppt_reload_current() {
    if (g_activeSource) {
        PerformPptLoad(g_activeSource, true);
    }
}

PptControllerDock::PptControllerDock(QWidget* parent) : QDockWidget("PPT & PDF Controller v1.1 (vMix Style)", parent) {
    QWidget* container = new QWidget(this);
    QVBoxLayout* mainLayout = new QVBoxLayout(container);

    QHBoxLayout* dualPreviewLayout = new QHBoxLayout();

    QGroupBox* activeBox = new QGroupBox("ACTIVE (LIVE)");
    QVBoxLayout* activeBoxLayout = new QVBoxLayout(activeBox);
    activePreviewLabel = new QLabel("No Slide");
    activePreviewLabel->setFixedSize(192, 108);
    activePreviewLabel->setAlignment(Qt::AlignCenter);
    activePreviewLabel->setStyleSheet("background-color: #111; border: 2px solid #e74c3c; color: #aaa;");
    activeBoxLayout->addWidget(activePreviewLabel, 0, Qt::AlignCenter);

    QGroupBox* nextBox = new QGroupBox("NEXT SLIDE (PREVIEW)");
    QVBoxLayout* nextBoxLayout = new QVBoxLayout(nextBox);
    nextPreviewLabel = new QLabel("End of Deck");
    nextPreviewLabel->setFixedSize(192, 108);
    nextPreviewLabel->setAlignment(Qt::AlignCenter);
    nextPreviewLabel->setStyleSheet("background-color: #111; border: 2px solid #2ecc71; color: #aaa;");
    nextBoxLayout->addWidget(nextPreviewLabel, 0, Qt::AlignCenter);

    dualPreviewLayout->addWidget(activeBox);
    dualPreviewLayout->addWidget(nextBox);

    statusLabel = new QLabel("Belum ada file PPT / PDF dimuat.");

    thumbnailList = new QListWidget();
    thumbnailList->setViewMode(QListView::IconMode);
    thumbnailList->setIconSize(QSize(144, 81));
    thumbnailList->setResizeMode(QListView::Adjust);
    thumbnailList->setSpacing(6);

    QHBoxLayout* btnLayout = new QHBoxLayout();
    QPushButton* btnPrev = new QPushButton("Prev");
    QPushButton* btnNext = new QPushButton("Next");
    btnReload = new QPushButton("Reload");
    btnBlackout = new QPushButton("Blackout");
    btnBlackout->setCheckable(true);
    btnPointer = new QPushButton("Pointer: ON");
    btnPointer->setCheckable(true);
    btnPointer->setChecked(true);

    btnLayout->addWidget(btnPrev);
    btnLayout->addWidget(btnNext);
    btnLayout->addWidget(btnReload);
    btnLayout->addWidget(btnBlackout);
    btnLayout->addWidget(btnPointer);

    mainLayout->addLayout(dualPreviewLayout);
    mainLayout->addWidget(statusLabel);
    mainLayout->addWidget(thumbnailList);
    mainLayout->addLayout(btnLayout);
    setWidget(container);

    connect(thumbnailList, &QListWidget::currentRowChanged, [](int row) {
        if (g_activeSource && row >= 0) {
            ppt_goto_slide(g_activeSource, row);
        }
    });

    connect(btnNext, &QPushButton::clicked, []() { ppt_next_slide(); });
    connect(btnPrev, &QPushButton::clicked, []() { ppt_prev_slide(); });
    connect(btnReload, &QPushButton::clicked, []() { ppt_reload_current(); });

    connect(btnBlackout, &QPushButton::toggled, [](bool checked) {
        if (g_activeSource) g_activeSource->is_blackout = checked;
    });

    connect(btnPointer, &QPushButton::toggled, [this](bool checked) {
        g_pointerEnabled = checked;
        btnPointer->setText(checked ? "Pointer: ON" : "Pointer: OFF");
    });

    QTimer* watchTimer = new QTimer(this);
    connect(watchTimer, &QTimer::timeout, []() {
        if (g_activeSource && !g_activeSource->current_ppt_file.empty()) {
            QFileInfo fi(QString::fromStdString(g_activeSource->current_ppt_file));
            if (fi.exists()) {
                qint64 currentMod = fi.lastModified().toMSecsSinceEpoch();
                if (g_activeSource->last_modified_ms > 0 && currentMod > g_activeSource->last_modified_ms) {
                    g_activeSource->last_modified_ms = currentMod;
                    PerformPptLoad(g_activeSource, true);
                }
            }
        }
    });
    watchTimer->start(2000);
}

void PptControllerDock::setStatusText(const QString& text) {
    statusLabel->setText(text);
}

void PptControllerDock::updateDualPreview(const std::vector<std::string>& imagePaths, int currentIndex) {
    if (currentIndex >= 0 && currentIndex < (int)imagePaths.size()) {
        QPixmap activePix(QString::fromStdString(imagePaths[currentIndex]));
        activePreviewLabel->setPixmap(activePix.scaled(192, 108, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    }
    int nextIndex = currentIndex + 1;
    if (nextIndex >= 0 && nextIndex < (int)imagePaths.size()) {
        QPixmap nextPix(QString::fromStdString(imagePaths[nextIndex]));
        nextPreviewLabel->setPixmap(nextPix.scaled(192, 108, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    } else {
        nextPreviewLabel->clear();
        nextPreviewLabel->setText("End of Presentation");
    }
}

void PptControllerDock::loadThumbnails(const std::vector<std::string>& imagePaths) {
    thumbnailList->clear();
    for (size_t i = 0; i < imagePaths.size(); ++i) {
        QPixmap pix(QString::fromStdString(imagePaths[i]));
        QListWidgetItem* item = new QListWidgetItem(
            QIcon(pix.scaled(144, 81, Qt::KeepAspectRatio, Qt::SmoothTransformation)),
            QString("Slide %1").arg(i + 1)
        );
        thumbnailList->addItem(item);
    }
    statusLabel->setText(QString("Total Slide: %1 (Auto-Sync ON)").arg(imagePaths.size()));
}

void PptControllerDock::setSelectedIndex(int index) {
    thumbnailList->blockSignals(true);
    thumbnailList->setCurrentRow(index);
    thumbnailList->blockSignals(false);
    statusLabel->setText(QString("Slide %1 dari %2 | Auto-Sync ON").arg(index + 1).arg(thumbnailList->count()));
}

static const char* ppt_get_name(void* unused) {
    UNUSED_PARAMETER(unused);
    return "PowerPoint / PDF Presentation (vMix Style)";
}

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
    memset(&data->current_image, 0, sizeof(data->current_image));
    g_activeSource = data;
    ppt_update(data, settings);
    return data;
}

static void ppt_destroy(void* data_ptr) {
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    if (g_activeSource == data) g_activeSource = nullptr;
    CleanupPowerPointSession(data);
    obs_enter_graphics();
    gs_image_file_free(&data->current_image);
    if (data->live_texture) gs_texture_destroy(data->live_texture);
    obs_leave_graphics();
    delete data;
}

static void ppt_defaults(obs_data_t* settings) {
    // Default false agar warna 100% akurat & tajam dari export PNG, bisa dicentang jika butuh animasi/video
    obs_data_set_default_bool(settings, "live_anim_mode", false);
}

static obs_properties_t* ppt_properties(void* unused) {
    UNUSED_PARAMETER(unused);
    obs_properties_t* props = obs_properties_create();
    obs_properties_add_path(
        props, "ppt_file", "File Presentasi (.pptx / .ppt / .pdf)",
        OBS_PATH_FILE, "Presentation Files (*.pptx *.ppt *.pdf)", NULL
    );
    obs_properties_add_bool(
        props, "live_anim_mode",
        "Live Animation & Video Mode (Khusus .pptx/.ppt beranimasi atau video)"
    );
    return props;
}

static void ppt_video_tick(void* data_ptr, float seconds) {
    UNUSED_PARAMETER(seconds);
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    if (data->is_pdf_file || !data->live_anim_mode || !data->slideShowHwnd || !IsWindow(data->slideShowHwnd)) return;

    RECT rc;
    GetClientRect(data->slideShowHwnd, &rc);
    uint32_t w = rc.right - rc.left;
    uint32_t h = rc.bottom - rc.top;
    if (w == 0 || h == 0) return;

    HDC hdcWindow = GetDC(data->slideShowHwnd);
    HDC hdcMem = CreateCompatibleDC(hdcWindow);
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -(LONG)h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* pBits = nullptr;
    HBITMAP hBitmap = CreateDIBSection(hdcMem, &bmi, DIB_RGB_COLORS, &pBits, NULL, 0);
    if (hBitmap && pBits) {
        HGDIOBJ hOld = SelectObject(hdcMem, hBitmap);
        PrintWindow(data->slideShowHwnd, hdcMem, 2);

        // Paksa Alpha byte (byte ke-4 setiap piksel BGRA) menjadi 0xFF agar warna tidak pudar/transparan di OBS
        uint32_t* pixels = static_cast<uint32_t*>(pBits);
        size_t totalPixels = static_cast<size_t>(w) * static_cast<size_t>(h);
        for (size_t i = 0; i < totalPixels; ++i) {
            pixels[i] |= 0xFF000000;
        }

        obs_enter_graphics();
        // Gunakan GS_BGRX agar kanal warna B-G-R & sRGB dirender akurat 100% sesuai Windows GDI/DirectX
        if (!data->live_texture || data->live_cx != w || data->live_cy != h) {
            if (data->live_texture) gs_texture_destroy(data->live_texture);
            data->live_texture = gs_texture_create(w, h, GS_BGRX, 1, nullptr, GS_DYNAMIC);
            data->live_cx = w;
            data->live_cy = h;
        }
        if (data->live_texture) {
            gs_texture_set_image(data->live_texture, (const uint8_t*)pBits, w * 4, false);
        }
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

    // Gunakan obs_source_draw agar OBS menangani konversi warna sRGB secara akurat
    if (!data->is_pdf_file && data->live_anim_mode && data->live_texture) {
        obs_source_draw(data->live_texture, 0, 0, data->live_cx, data->live_cy, false);
    } else if (data->current_image.loaded) {
        obs_source_draw(data->current_image.texture, 0, 0, data->current_image.cx, data->current_image.cy, false);
    }
}

static uint32_t ppt_get_width(void* data_ptr) {
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    if (!data->is_pdf_file && data->live_anim_mode && data->live_texture) return data->live_cx;
    return data->current_image.loaded ? data->current_image.cx : 1920;
}

static uint32_t ppt_get_height(void* data_ptr) {
    auto* data = static_cast<ppt_source_data*>(data_ptr);
    if (!data->is_pdf_file && data->live_anim_mode && data->live_texture) return data->live_cy;
    return data->current_image.loaded ? data->current_image.cy : 1080;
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
    return true;
}

void obs_module_unload(void) {
    if (g_keyboardHook) {
        UnhookWindowsHookEx(g_keyboardHook);
        g_keyboardHook = NULL;
    }
}
