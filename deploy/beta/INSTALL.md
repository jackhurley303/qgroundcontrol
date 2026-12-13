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
- **The QDrive sign-in.** The beta saves your QDrive sign-in in the same place in your system's saved-password store (the keychain) as official QGroundControl with QDrive.
  This does not apply on Android.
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
1. Open it. The window holds `QGroundControl QDrive Beta.app` and a shortcut to the `Applications` folder. The shortcut has an arrow. The window shows no drag arrow and no text that says to drag.
1. Drag `QGroundControl QDrive Beta.app` onto `Applications`. Official QGroundControl stays in place.
1. If a copy of the beta is already there, macOS asks whether to replace it.
   The tested prompt offered "Keep Both", "Stop" and "Replace".
   Choose "Replace" only to put this copy over the other one.
1. Open `QGroundControl QDrive Beta.app` from Finder. macOS blocks it because the app is not signed.
   The box says `"QGroundControl QDrive Beta" Not Opened`.
   It also says `Apple could not verify "QGroundControl QDrive Beta" is free of malware that may harm your Mac or compromise your privacy.`
   It has two buttons, "Move to Trash" and "Done". Choose "Done". Do not choose "Move to Trash".
1. Open System Settings. Go to Privacy & Security and scroll to the Security part.
   It says `"QGroundControl QDrive Beta" was blocked to protect your Mac.` Click "Open Anyway".
   The words and steps were the same on macOS 26 and macOS 27.
1. A box asks `Open "QGroundControl QDrive Beta"?` and says Apple is not able to verify the app. Click "Open Anyway".
1. macOS asks for an administrator name and password. Type them.
1. The app opens. It then asks for access to your Documents folder and for your location.
   In the test, the user chose "Allow" for both.
   The beta probably needs the Documents folder to save its files.
   "Don't Allow" was not tested, so its effect is unknown.

Start the beta from Finder, by double-click. Do not start it from Terminal.
A start from Terminal probably uses Terminal's access to the Documents folder, so the beta may not see your files.
This is probable, not proven.

Go to "Install QDrive" below.

## Windows

These steps were measured with Edge only. Other browsers may show other words.

1. Download the `.exe` file.
1. Run the `.exe` file. In Edge, the Downloads panel says that the file `isn't commonly downloaded`.
1. Open the file's menu in that panel and choose "Keep".
1. Edge then says `Microsoft Defender SmartScreen couldn't verify if this file is safe because it isn't commonly downloaded.`
   It also says `Publisher: Unknown`.
1. Click the small arrow next to "Delete" and choose "Keep anyway".
1. Choose "Open file". The beta never showed "More info" or "Run anyway".
1. Windows shows User Account Control: `Do you want to allow this app from an unknown publisher to make changes to your device?`
   Choose "Yes" to let the installer continue.
1. Finish the installer. It installs into a folder named `QGroundControl QDrive Beta`.
   Official QGroundControl stays in its own folder.
1. Start the beta from the Start menu. The installer puts a shortcut there.
   The installer's Start menu folder is named `QGroundControl QDrive Beta AMD64 5.2.0`.
   In the build tested, the shortcut was named `QGroundControl`, not `QGroundControl QDrive Beta`.
   So a search for the beta found nothing.
   A build cut after this change names the shortcut `QGroundControl QDrive Beta`. This comes from the code, not from a test.

To remove the beta, open Windows Settings, then Apps, then Installed apps.
Find `QGroundControl QDrive Beta`, open its "..." menu and choose "Uninstall". Official QGroundControl stays in the list.

The uninstaller removes the beta's own settings folder, `QGC-QDrive-Beta`.
It also removes the Windows crash-report setting (a Windows Error Reporting key) for `QGroundControl.exe`.
Official QGroundControl uses the same setting.
If you keep official QGroundControl, it may stop saving crash reports until you reinstall it.
This comes from reading the uninstaller script, not from a test.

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

A browser download showed no warning on Linux. An AppImage does not install, so the beta never appears in your Apps list.

**Serial devices.** At first start, a box inside the app may say the current user lacks permission to use serial devices.
Its text is:
`The current user does not have the correct permissions to access serial devices. You should also remove modemmanager since it interferes.
If you are using Ubuntu, execute the following commands to fix these issues:`
It then lists `sudo usermod -a -G dialout $USER` and `sudo apt-get remove modemmanager`.

**Keep your sign-in.** The app needs the Secret Service to keep your QDrive sign-in.
The Secret Service is the Linux desktop's saved-password store, such as GNOME Keyring or KWallet.
This comes from the code, not from a test.
On one desktop, a restart kept the sign-in and no prompt appeared. Whether its keyring was unlocked was not checked.
If no keychain is available, the app shows this notice:
"No keychain is available on this device, so QDrive keeps your sign-in in memory only. You will need to sign in again each time QGroundControl starts."
The sign-in is then lost when the app restarts.

Go to "Install QDrive" below.

## Android

You need an arm64 device (one with a 64-bit ARM processor).

The words below come from a tablet running Android 16 with Chrome. Other browsers and phones may differ.

1. Download the `.apk` file on the device.
1. Chrome first says `File might be harmful`. Choose "Download anyway".
1. Open the file. Android says `Permission required`.
   It also says `For your security, your tablet currently isn't allowed to install unknown apps from this source.`
   Choose "Settings".
1. The page `Install unknown apps` shows an "Allow permission" switch for Chrome. Turn it on.
   It warns that installing apps from this source may put your device at risk.
1. Go back. Android asks `Install this app?`. Choose "Install".
1. Android says `App installed`. Choose "Open". No Play Protect prompt appeared on the tablet tested.
1. On first start, the app opens an `All files access` page with an "Allow permission" switch, off.
   The page says the app will be able to read, modify and delete all files on the tablet.
   The test did not record what the user chose, so it is not measured whether the beta needs this switch on.
1. The app then asks to access the device's location.
   The test did not record the answer, so it is not measured what happens if you choose "Don't allow".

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

Removing the beta does not remove official QGroundControl.
On macOS, Windows and Linux it does not remove your files in `~/Documents/QGroundControl Daily`.

On macOS, Windows and Linux, the QDrive sign-in also stays in the saved-password store after you remove the beta.
Official QGroundControl with QDrive uses the same place.
This comes from the code, not from a test on a machine.
Remove the saved sign-in from the saved-password store only if you no longer use QDrive.

### macOS

1. Drag `/Applications/QGroundControl QDrive Beta.app` to the Trash.
1. To remove its data, delete the folder `~/Library/Application Support/QGC-QDrive-Beta`.
1. To remove its settings, delete the file `~/.config/jackhurley303.github.io/QGroundControl Daily.ini`.

Use Finder for the last two.
Terminal also works, but a path with a space needs straight quote marks around it.
In the test, a pasted quoted `rm` failed because the quote marks did not survive the paste.
Check that your pasted line still has its quote marks before you press Return.
Here is one full example:

```bash
rm -r "$HOME/Library/Application Support/QGC-QDrive-Beta"
```

Use the same form for the settings file.
An unquoted path with a space is split in two. The command then fails, or it can touch the wrong item.

### Windows

Uninstall `QGroundControl QDrive Beta`, as in the Windows section above.

### Linux

1. Delete the `.AppImage` file. The beta is not in the Apps list, so remove it with `rm`, or with your file manager.
   Run `rm` in the folder that holds the file. For example:

   ```bash
   rm QGroundControl-QDrive-Beta-*-linux-x86_64.AppImage
   ```

1. To remove its data, delete the folder `~/.local/share/QGC-QDrive-Beta`.
1. To remove its settings, delete the folder `~/.config/QGC-QDrive-Beta`.

   ```bash
   rm -r ~/.local/share/QGC-QDrive-Beta ~/.config/QGC-QDrive-Beta
   ```

### Android

Uninstall the app named `QGroundControl QDrive Beta`. Official QGroundControl stays installed.

The beta saves your files in its own app folder:
`/storage/emulated/0/Android/data/io.github.jackhurley303.qgroundcontrol.beta/files/QGroundControl Daily`.
On the tablet tested, uninstalling the beta removed that folder. The prompt had no "keep app data" choice.
Copy any file you want to keep out of that folder before you uninstall.
