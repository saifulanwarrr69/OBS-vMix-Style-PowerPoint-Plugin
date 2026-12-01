<div align="center">
  <img src="banner.png" alt="OBS vMix-Style PowerPoint Plugin Banner" width="100%" />

  # OBS vMix-Style PowerPoint Plugin (`obs-vmix-ppt`)

  **Kontrol presentasi PowerPoint langsung di dalam OBS Studio layaknya vMix — lengkap dengan auto-generate slide, panel thumbnail, dan dukungan wireless pointer.**

  ![Platform](https://img.shields.io/badge/Platform-Windows%2010%2F11%20(64--bit)-0078D6?style=for-the-badge&logo=windows&logoColor=white)
  ![OBS Studio](https://img.shields.io/badge/OBS%20Studio-30.x%2B-302E31?style=for-the-badge&logo=obsstudio&logoColor=white)
  ![PowerPoint](https://img.shields.io/badge/MS%20PowerPoint-COM%20Interop-B7472A?style=for-the-badge&logo=microsoftpowerpoint&logoColor=white)
</div>

---

## Fitur Utama

* **Input File PPT Langsung:** Masukkan file `.pptx` atau `.ppt` langsung sebagai *Source* di OBS tanpa perlu *Window Capture* atau membagi layar monitor.
* **Auto-Generate Slide 1080p:** Seluruh slide otomatis diubah menjadi gambar beresolusi `1920x1080` di latar belakang sehingga ringan dan bebas *lag*.
* **Panel Kontrol Mirip vMix:** Dilengkapi *dock* khusus berisi pratinjau *thumbnail* semua slide, tombol **Prev / Next**, **Blackout**, dan indikator nomor slide aktif.
* **Dukungan Wireless Presenter (Pointer):** Alat pointer USB tetap bisa menggeser slide meskipun operator sedang mengklik *scene* lain atau mengatur audio di OBS.

---

## Prasyarat Sistem

* **Windows 10 / Windows 11** (64-bit)
* **OBS Studio** versi 30.x atau lebih baru (64-bit)
* **Microsoft PowerPoint Desktop** (Office 2016 / 2019 / 2021 / Microsoft 365) sudah terinstal dan aktif di komputer yang sama.

---

## Cara Instalasi

### Opsi 1: Menggunakan Installer `.exe` *(Paling Mudah)*
1. Buka tab **Actions** pada repositori ini, pilih hasil *build* terbaru yang bercentang hijau, lalu unduh **`OBS-vMix-PPT-Plugin-Windows.zip`** di bagian **Artifacts**.
2. Ekstrak file `.zip` tersebut.
3. **Tutup aplikasi OBS Studio** terlebih dahulu.
4. Klik dua kali **`obs-vmix-ppt-installer.exe`** *(jika muncul peringatan Windows SmartScreen, klik **More info → Run anyway**)* dan ikuti petunjuk instalasi hingga selesai.

### Opsi 2: Instalasi Manual `.dll`
1. Ekstrak file `obs-vmix-ppt-windows-x64.zip`.
2. Salin file `obs-vmix-ppt.dll` ke folder plugin OBS Studio Anda:
   ```text
   C:\Program Files\obs-studio\obs-plugins\64bit\

