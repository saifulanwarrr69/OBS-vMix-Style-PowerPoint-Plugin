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

* **Direct PowerPoint Input:** Load `.pptx` or `.ppt` files directly as a *Source* in OBS without using *Window Capture* or dedicating a secondary monitor.
* **Auto-Generate 1080p Slides:** Automatically exports all presentation slides into `1920x1080` PNG images in the background for smooth, lag-free playback.
* **vMix-Style Dock Controller:** Includes a dedicated dock panel featuring a visual thumbnail grid of all slides, **Prev / Next** navigation buttons, an instant **Blackout** toggle, and an active slide counter.
* **Global Wireless Presenter (Clicker) Support:** Captures *Next / Previous* signals from USB wireless clickers at the OS level, allowing presenters to advance slides even when the operator is clicking other scenes or adjusting audio in OBS.

---

## System Requirements

* **Windows 10 / Windows 11** (64-bit)
* **OBS Studio** version 30.x or newer (64-bit)
* **Microsoft PowerPoint Desktop** (Office 2016 / 2019 / 2021 / Microsoft 365) installed and activated on the same PC.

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
1. In the Sources panel, click the + icon → select PowerPoint Presentation (vMix Style) → click OK.
2. Click Browse, select your .pptx or .ppt file from your computer, and click OK.
3. Wait a few seconds—Microsoft PowerPoint will briefly open minimized in the background to export all slides, then close automatically.
4. All slides will appear as thumbnails in the PPT Controller (vMix Style) dock, and the first slide will immediately display on your OBS canvas.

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
