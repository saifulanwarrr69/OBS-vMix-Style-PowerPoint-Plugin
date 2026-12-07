<div align="center">
  <img src="banner.png" alt="OBS vMix-Style PowerPoint Plugin Banner" width="100%" />

  # OBS vMix-Style PowerPoint Plugin (`obs-vmix-ppt`)

  **Control PowerPoint presentations directly inside OBS Studio just like vMix — complete with automatic slide generation, a thumbnail dock panel, and wireless presenter (clicker) support.**

  ![Platform](https://img.shields.io/badge/Platform-Windows%2010%2F11%20(64--bit)-0078D6?style=for-the-badge&logo=windows&logoColor=white)
  ![OBS Studio](https://img.shields.io/badge/OBS%20Studio-30.x%2B-302E31?style=for-the-badge&logo=obsstudio&logoColor=white)
  ![PowerPoint](https://img.shields.io/badge/MS%20PowerPoint-COM%20Interop-B7472A?style=for-the-badge&logo=microsoftpowerpoint&logoColor=white)
</div>

---

## Key Features

* **Direct Input Source (`PowerPoint / PDF Presentation (vMix Style)`):** Add presentations directly as a clean video source in any OBS Scene without capturing desktop windows.
* **Native PDF Engine with Progressive Instant Loading:**
  * Renders `.pdf` files natively using Windows' built-in PDF engine—no Microsoft PowerPoint required for PDFs.
  * **Zero UI Freeze:** Large 50–200+ page PDF decks display Slide 1 in under a second while remaining pages load asynchronously in the background.
* **vMix-Style Controller Dock:**
  * **Dual Preview Monitors:** Real-time **ACTIVE (LIVE)** and **NEXT SLIDE (PREVIEW)** thumbnails at the top of the dock.
  * **Visual Thumbnail Grid:** Click any slide thumbnail to jump directly to that slide.
  * **Instant Blackout Toggle:** Hide/black out the presentation output with one click without removing the source.
* **Global Presenter Clicker / Wireless Remote Support:**
  * Intercepts standard presenter remote keys (`Page Down` / `Right Arrow` for Next, `Page Up` / `Left Arrow` for Previous) even when OBS is not the focused window.
  * Includes a quick **Pointer: ON/OFF** toggle in the dock.
* **Auto-Sync File Watcher & Reload:** Automatically detects file modifications on disk and updates slides in-place without losing your current slide index.
* **Live Animation & Video Mode:** Optional real-time PowerPoint Slide Show capture mode for `.pptx`/`.ppt` presentations with animations and embedded videos.
  
---

## System Requirements

* **OS:** Windows 10 / Windows 11 (64-bit)
* **OBS Studio:** Version 31.0 or newer (tested on **OBS Studio 32.x – 33.0.3**)
* **Microsoft PowerPoint Desktop:** Required **only** when loading `.pptx` or `.ppt` files (not required for `.pdf` files).

---

## Installation

### Option 1: Using the Windows `.exe` Installer *(Recommended)*
1. Open the **Actions** tab in this repository, select the latest successful build (green checkmark), and download **`OBS-vMix-PPT-Plugin-Windows.zip`** under **Artifacts**.
2. Extract the downloaded `.zip` archive.
3. **Close OBS Studio** before proceeding.
4. Double-click **`obs-vmix-ppt-installer.exe`** *(if a Windows SmartScreen prompt appears, click **More info → Run anyway**)* and follow the installation wizard.

### Option 2: Manual `.dll` Installation
1. Extract `obs-vmix-ppt-windows-x64.zip`.
2. Copy `obs-vmix-ppt.dll` into your OBS Studio 64-bit plugins directory:
   ```text
   C:\Program Files\obs-studio\obs-plugins\64bit\

---

## How to Use in OBS Studio
### Step 1: Open the Controller Panel (Dock)
1. Launch OBS Studio.
2. The PPT Controller (vMix Style) panel will automatically appear on your OBS screen.
3. If the panel is hidden or accidentally closed, navigate to the top menu Docks → PPT Controller (vMix Style), then drag and dock it to your preferred side of the OBS interface.

### Step 2: Load a PowerPoint File
1. In OBS Studio, click **`+`** under **Sources** and select **`PowerPoint / PDF Presentation (vMix Style)`**.
2. Click **Browse** and select your `.pptx`, `.ppt`, or `.pdf` presentation file.
3. *(Optional)* Enable **Live Animation & Video Mode** if your `.pptx` deck uses slide animations or embedded video playback.
4. Open the controller dock via **Docks → PPT & PDF Controller v1.1 (vMix Style)** and dock it anywhere in your OBS workspace.
5. Use your wireless presenter clicker, thumbnail grid, or **Prev / Next / Blackout** buttons to run your presentation live.

### Step 3: Control Slides During a Live Broadcast
1. Jump to Any Slide: Click directly on any slide thumbnail in the PPT Controller panel to display it immediately on the OBS canvas.
2. Sequential Navigation: Use the Prev and Next buttons at the bottom of the controller panel.
3. Instant Blackout: Click the Blackout button to temporarily hide the slide output with a black screen without removing the source from your scene.
4. Using a Wireless Presenter (Clicker):
5. Plug your wireless clicker's USB receiver into the computer.
6. Ensure the status button at the bottom of the controller panel reads Pointer: ON.
7. The speaker can press Next / Previous on the clicker to advance slides even while the operator interacts with other OBS panels.
8. Click the button to switch it to Pointer: OFF whenever you want to temporarily lock the clicker (e.g., during Q&A sessions).

---

## Still Having Issues?

If the plugin still fails to load or export slides after following the steps above, please read the included **[Troubleshooting Guide (`TROUBLESHOOTING.pdf`)](TROUBLESHOOTING.pdf)** for detailed step-by-step solutions and log diagnostics.

## Support This Project

If you find this plugin helpful for your broadcasts or events and would like to support future updates, feel free to buy me a coffee or donate:

* **International Supporters (PayPal / Card):**

  [![Ko-fi](https://img.shields.io/badge/Ko--fi-Support%20on%20Ko--fi-FF5E5B?style=for-the-badge&logo=ko-fi&logoColor=white)](https://ko-fi.com/saifulanwar94)


* **Indonesian Supporters (QRIS / GoPay / OVO / DANA / Bank Transfer):**

  [![Saweria](https://img.shields.io/badge/Saweria-Donasi%20via%20Saweria-FAAD14?style=for-the-badge&logo=buymeacoffee&logoColor=black)](https://saweria.co/saifulanwarrr94)
