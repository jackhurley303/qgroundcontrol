# QGroundControl QDrive Beta: setup notes

This page tells you how to install the beta on macOS, Windows, Linux or Android. It also tells you how to install QDrive, make an account and remove the beta.

The beta is not signed. Your system shows a warning when you open it for the first time. Each section below tells you what to do.

## What to know first

- The beta is called `QGroundControl QDrive Beta`.
- It installs beside official QGroundControl. It does not replace it.
- It keeps its own settings and its own app data.
- Android only: the beta has its own package id (the name Android uses to tell apps apart), `io.github.jackhurley303.qgroundcontrol.beta`. Official QGroundControl stays installed.

The beta still shares three things with official QGroundControl:

- **The save folder.** On macOS, Windows and Linux, both save files in `~/Documents/QGroundControl Daily`. On Android the beta saves in its own app folder. See "Android".
- **The QDrive sign-in.** The beta saves your QDrive sign-in in the same place in your system's saved-password store (the keychain) as official QGroundControl with QDrive. This does not apply on Android.
- **The Windows crash-report setting.** Windows keeps one setting that saves crash reports for QGroundControl. Both apps use it. The beta's uninstaller removes it. See "Windows".

Download the file for your system from the release page. The file name is `QGroundControl-QDrive-Beta-<version>-<platform>.<ext>`.

- macOS: the file ends in `-macos.dmg`.
- Windows: the file ends in `-windows-x64.exe`.
- Linux: the file ends in `-linux-x86_64.AppImage`.
- Android: the file ends in `-android.apk`.

The release page also holds `SHA256SUMS.txt`. It lists a checksum for each file.

## macOS

You need macOS 14.4 or later.

1. Download the `.dmg` file.
1. Open it. The `.dmg` holds `QGroundControl QDrive Beta.app`. `TODO(H2)`: how the window looks, and whether it shows an Applications shortcut.
1. Drag `QGroundControl QDrive Beta.app` into `/Applications`. Official QGroundControl stays in place.
1. Open `QGroundControl QDrive Beta.app`. macOS blocks it because the app is not signed. `TODO(H2)`: the exact words of this warning. IDEA-004 expects: System Settings, Privacy & Security, "Open Anyway".
1. Open System Settings. Go to Privacy & Security. Find the beta in the list. Click "Open Anyway". `TODO(H2)`: the exact steps and words on macOS 26 and macOS 27.
1. Open the beta again. `TODO(H2)`: any last confirmation macOS asks for.

Go to "Install QDrive" below.

## Windows

1. Download the `.exe` file.
1. Run it. `TODO(H2)`: the exact words of the SmartScreen warning. IDEA-004 expects: "More info", then "Run anyway".
1. Finish the installer. It installs into a folder named `QGroundControl QDrive Beta`. Official QGroundControl stays in its own folder.
1. Start `QGroundControl QDrive Beta`. `TODO(H2)`: where the installer puts its shortcut.

To remove the beta, uninstall `QGroundControl QDrive Beta`. `TODO(H2)`: the exact place in Windows Settings.

The uninstaller removes the beta's own settings folder, `QGC-QDrive-Beta`. It also removes the Windows crash-report setting (a Windows Error Reporting key) for `QGroundControl.exe`. Official QGroundControl uses the same setting. If you keep official QGroundControl, it may stop saving crash reports until you reinstall it. This comes from reading the uninstaller script, not from a test.

Go to "Install QDrive" below.

## Linux

You need Ubuntu 24.04 or newer, on x86_64.

1. Download the `.AppImage` file.
1. Open a terminal in the folder that holds the download. Run the next two commands there. Keep only one beta file in the folder.
1. Make the file executable.

   ```bash
   chmod +x QGroundControl-QDrive-Beta-*-linux-x86_64.AppImage
   ```

1. Start it. Double-click it in your file manager, or run it from a terminal.

   ```bash
   ./QGroundControl-QDrive-Beta-*-linux-x86_64.AppImage
   ```

`TODO(H2)`: whether a browser download shows a warning on Linux.

**Keep your sign-in.** The app needs the Secret Service (the Linux desktop's saved-password store, such as GNOME Keyring or KWallet) to keep your QDrive sign-in. This comes from the code, not from a test. `TODO(H2)`: confirm that an unlocked keyring keeps the sign-in after a restart. If no unlocked keyring exists, the app shows this notice: "No keychain is available on this device, so QDrive keeps your sign-in in memory only. You will need to sign in again each time QGroundControl starts." The sign-in is then lost when the app restarts.

Go to "Install QDrive" below.

## Android

You need an arm64 device (one with a 64-bit ARM processor).

1. Download the `.apk` file on the device.
1. Open it. Android asks you to allow installs from unknown apps. `TODO(H2)`: the exact words of this prompt on Android 16.
1. Allow the installs, then finish the install. `TODO(H2)`: the exact steps.
1. Open `QGroundControl QDrive Beta`. On first start the app asks for access to all files. Turn it on, then go back. It also asks for location. You may choose "Don't allow".

Go to "Install QDrive" below.

## Install QDrive

QDrive is not part of the installer. You install it from the plugin catalog inside the app.

1. Open the beta.
1. Tap or click the `Q` icon at the top left.
1. Choose Settings.
1. Open Plugins, then Browse. The default catalog address is `https://jackhurley303.github.io/qgc-plugin-catalog/index.json`.
1. Find Q-Drive. Press Install.
1. A box asks "Install Q-Drive?". Press Ok.
1. A banner says "Q-Drive is installed.". Q-Drive now shows in the Installed list as Active.

Q-Drive then shows in the same `Q` menu.

## Make a QDrive account

You need an invite code. The person who invited you sends it to you. Never post it in public.

1. Open the `Q` menu. Choose Q-Drive.
1. On the sign-in page, press "Have an invite code? Create account".
1. Fill in the invite code, a username, your email and a password. A username may use letters, digits, `.`, `_` and `-`. It must start with a letter or a digit.
1. Press "Create account".
1. Check your email for a verification code. Enter it where the app asks, then press "Verify".
1. Go back to the sign-in page. Sign in with your username and password.

## Remove the beta

Removing the beta does not remove official QGroundControl. On macOS, Windows and Linux it does not remove your files in `~/Documents/QGroundControl Daily`.

On macOS, Windows and Linux, the QDrive sign-in also stays in the saved-password store after you remove the beta. Official QGroundControl with QDrive uses the same place. This comes from the code, not from a test on a machine. Remove the saved sign-in from the saved-password store only if you no longer use QDrive.

### macOS

1. Drag `/Applications/QGroundControl QDrive Beta.app` to the Trash.
1. To remove its data, delete the folder `~/Library/Application Support/QGC-QDrive-Beta`.
1. To remove its settings, delete the file `~/.config/jackhurley303.github.io/QGroundControl Daily.ini`.

### Windows

Uninstall `QGroundControl QDrive Beta`, as in the Windows section above.

### Linux

1. Delete the `.AppImage` file.
1. To remove its data, delete the folder `~/.local/share/QGC-QDrive-Beta`.
1. To remove its settings, delete the folder `~/.config/QGC-QDrive-Beta`.

### Android

Uninstall the app named `QGroundControl QDrive Beta`. Official QGroundControl stays installed.

The beta saves your files in its own app folder: `/storage/emulated/0/Android/data/io.github.jackhurley303.qgroundcontrol.beta/files/QGroundControl Daily`. Android normally deletes an app's own folder when you uninstall the app. No test measured this for the beta. Copy any file you want to keep out of that folder before you uninstall.
