# T-HMI OS
Standalone firmware for the LilyGO T-HMI: launcher, SD music player (I2S out), file browser, notes (saved as BMP on SD). No server, no Wi-Fi.

## Install (no terminal)
1. Create a new GitHub repo, upload everything in this folder (drag and drop in the web page).
2. Repo Settings > Pages > Source: **GitHub Actions**.
3. Wait for the Actions run to finish (green), open your Pages link, plug in the T-HMI, click **Install**.

## Optional SD /config.txt
bclk=17
lrc=18
dout=21
volume=0.4
tswap=0
txinv=0
tyinv=0

## Bluetooth headphones (second board)
Edit `headphone_name.txt` (first line = exact Bluetooth name of your headphones) before uploading. The Pages site has a second Install button for a classic ESP32 board. Wiring is on the page. Music must be 44.1 kHz MP3.

## Wi-Fi, podcasts, videos
SD `/config.txt` also takes `ssid=YourWifi` and `pass=YourPassword`.
- Podcasts: edit `/podcasts.txt` on the SD (one line each: `Name|RSS feed URL`). Tap an episode to download it into /music/podcasts.
- Videos: put `.avi` files (MJPEG, 320x240) in `/videos`. A same-name `.mp3` next to it gives sound. Touch the screen to stop.

## Linux AppImage installer
The Pages site also offers `T-HMI-Installer.AppImage`: a window with a port list and two buttons (T-HMI, Bluetooth board). Needs serial permission (group `uucp` on Arch, `dialout` on Debian/Ubuntu).
