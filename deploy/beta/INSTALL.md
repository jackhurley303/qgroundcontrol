# QGroundControl QDrive Beta: setup notes

This page tells you how to install the beta on macOS, Windows, Linux or Android. It also tells you how to install QDrive, make an account and remove the beta.

The Windows installer is unsigned, so Windows SmartScreen shows a warning when you open it.
The macOS app is signed, and Apple checks it for malicious software.
Linux and Android show their own prompts. Each section below lists what to expect.

## What to know first

- The beta is called `QGroundControl QDrive Beta`.
- It installs beside official QGroundControl. It does not replace it.
- It keeps its own settings and its own app data.
- Android only: the beta has its own package id (the name Android uses to tell apps apart), `io.github.jackhurley303.qgroundcontrol.beta`. Official QGroundControl stays installed.

The beta still shares three things with official QGroundControl:

- **The save folder.** On macOS, Windows and Linux, both save files in `~/Documents/QGroundControl Daily`. On Android the beta saves in its own app folder. See "Android".
- **The QDrive sign-in.** The beta saves your QDrive sign-in in the same place in your system's saved-password store (the keychain) as official QGroundControl with QDrive.
  This does not apply on Android.
- **The Windows crash-report setting.** Windows keeps one registry entry that turns on crash reports for QGroundControl. Both apps use it. The beta's uninstaller removes it. See "Windows".

Download the file for your system from the release page. The file name is `QGroundControl-QDrive-Beta-<version>-<platform>.<ext>`.

- macOS: the file ends in `-macos.dmg`.
- Windows: the file ends in `-windows-x64.exe`.
- Linux: the file ends in `-linux-x86_64.AppImage`.
- Android: the file ends in `-android.apk`.

## macOS

You need macOS 14.4 or later. That is the minimum the build sets. We tested on macOS 26 and 27.

1. Download the `.dmg` file.
1. Open it. The window holds `QGroundControl QDrive Beta.app` and a shortcut to the `Applications` folder. The shortcut has an arrow. The window shows no drag arrow and no text that says to drag.
1. Drag `QGroundControl QDrive Beta.app` onto `Applications`. Official QGroundControl stays in place.
1. If a copy of the beta is already there, macOS asks whether to replace it.
   The prompt we saw offered "Keep Both", "Stop" and "Replace".
   It reads: `An item named "QGroundControl QDrive Beta" already exists in this location. Do you want to replace it with the one you're copying?`
   We saw it on a Mac mini when we copied beta.5 over beta.4. We also saw it earlier when we copied an older beta over a newer one.
   Choose "Replace" only to put this copy over the other one.
1. Open `QGroundControl QDrive Beta.app` from Finder. The first time, macOS asks whether to open an app downloaded from the Internet.
   The box reads: `"QGroundControl QDrive Beta" is an app downloaded from the Internet. Are you sure you want to open it?`
   Below that, it says which browser downloaded the file and that Apple checked it for malicious software.
   The box offers "Cancel" and "Open". Choose "Open". You do not need System Settings.
   We captured these words on a Mac mini after a Safari download.
   On a MacBook, the person who tested it did not note the words, and reports that System Settings was not needed.
1. The app opens. It then asks for access to your Documents folder and for your location.
   Both prompts showed on the first start of beta.4 on a MacBook.
   On the signed beta, the person who tested it reported choosing "Allow" on the location prompt. No log records the answer to the Documents prompt.
   The beta probably needs the Documents folder to save its files.
   We have not tested "Don't Allow".

Start the beta from Finder, by double-click. Do not start it from Terminal.
A start from Terminal probably uses Terminal's access to the Documents folder, so the beta may not see your files.
We have not tested this.

Go to "Install QDrive" below.

## Windows

We tested these steps with Edge only. Other browsers may show other words.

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
1. The installer puts two shortcuts in the Start menu, in the folder `QGroundControl QDrive Beta AMD64 5.2.0`.
   They are named `QGroundControl QDrive Beta` and `QGroundControl QDrive Beta (GPU Safe Mode)`.
   Searching for `QGroundControl QDrive` in Start finds both, with the beta's orange `Q` icon.
   Start with the first one.
   The second one starts the beta with software drawing. Try it only if the first one shows a broken screen. We have not tested it.
   We checked the shortcut names and where they point after an install with no windows (the installer's `/S` option).
   We have not tested starting the beta from the Start menu, or an install with the installer's windows.

To remove the beta, open Windows Settings, then Apps, then Installed apps.
Find `QGroundControl QDrive Beta`, open its "..." menu and choose "Uninstall". Official QGroundControl stays in the list.

The uninstaller removes the beta's own settings folder, `QGC-QDrive-Beta`.
It also removes the Windows crash-report setting for `QGroundControl.exe`. This is a registry entry that Windows Error Reporting reads.
Official QGroundControl uses the same setting.
If you keep official QGroundControl, it may stop saving crash reports until you reinstall it.
This comes from reading the uninstaller script. We have not tested it.

Go to "Install QDrive" below.

## Linux

You need a 64-bit Intel or AMD computer (x86_64). We tested only on Ubuntu 24.04. We have not tested other versions or other Linux systems.

1. Download the `.AppImage` file. An AppImage is one file that runs without an installer.
1. Open a terminal in the folder that holds the download. Run the next two commands there. Keep only one beta file in the folder.
1. Allow the file to run as a program.

   ```bash
   chmod +x QGroundControl-QDrive-Beta-*-linux-x86_64.AppImage
   ```

1. Start it. Double-click it in your file manager, or run it from a terminal.

   ```bash
   ./QGroundControl-QDrive-Beta-*-linux-x86_64.AppImage
   ```

A browser download showed no warning on Linux. The beta never appears in your Apps list, because the AppImage does not install.

**Serial devices.** At first start, a box inside the app may say the current user lacks permission to use serial devices.
Its text is:
`The current user does not have the correct permissions to access serial devices. You should also remove modemmanager since it interferes.
If you are using Ubuntu, execute the following commands to fix these issues:`
It then lists `sudo usermod -a -G dialout $USER` and `sudo apt-get remove modemmanager`.

**Keep your sign-in.** The app keeps your QDrive sign-in in the Linux desktop's saved-password store, such as GNOME Keyring or KWallet.
This comes from the code. We have not tested it on a machine without one.
On one desktop, a restart kept the sign-in and no prompt appeared. We did not check whether its keyring was unlocked.
If no saved-password store is available, the app shows this notice:
"No keychain is available on this device, so QDrive keeps your sign-in in memory only. You will need to sign in again each time QGroundControl starts."
The sign-in is then lost when the app restarts.

Go to "Install QDrive" below.

## Android

You need an arm64 device (one with a 64-bit ARM processor).
The build sets a minimum of Android 9. We tested only on a tablet running Android 16.

The words below come from that tablet, with Chrome. Other browsers and phones may differ.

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
   We have not tested whether the beta needs this switch on. The tablet's app ran with it off.
1. The app then asks to access the device's location.
   We chose "Don't allow" on the tablet. The app still opened and showed its map. We did not test more than that.

Go to "Install QDrive" below.

## Update the beta

Download the new file from the release page first.
An update does not touch official QGroundControl.

### How you learn of an update

The beta reads a small file on GitHub each time it starts. If that file names a newer beta, the app shows three signs.
After beta.5 replaced beta.4, Linux and Windows showed none of the three.
macOS showed no badge and no "Update" button.
On Android we saw no box and no badge after the update. A later check found no "Update" button in beta.5.

1. A box titled `New Version Available`.
   It reads: `There is a newer version of QGroundControl QDrive Beta available. You can download it from https://github.com/jackhurley303/qgroundcontrol/releases.`
   It has one button, "Ok". It shows once for each new version, so you do not see it again for the same one.
1. A blue badge on the `Q` icon at the top left. It shows at every start until you update.
1. A blue "Update" button in the menu behind that `Q` icon. It sits above the footer that names your version.
   It asks your system to open `https://github.com/jackhurley303/qgroundcontrol/releases`.
   We clicked it on Linux and Windows, and the app asked for that page. No browser opened there, because the test apps had none.
   We did not click it on macOS.
   On Android we tapped it, and Chrome opened that page.

On beta.4, we saw all three signs on macOS, Linux and Android.
On Windows we saw the badge and the button, and the person who tested it reports the box.

### Update on macOS

1. Open the new `.dmg` and drag `QGroundControl QDrive Beta.app` onto `Applications`.
1. macOS asks whether to replace the old copy. Choose "Replace". The words are in step 4 of the install steps above.
1. Start the beta from Finder, as above.

We installed beta.5 over beta.4 on a Mac mini and a MacBook. The person who tested them reports that both were still signed in to QDrive afterward, with no keychain prompt.
The footer then read `QGroundControl QDrive Beta 5.2.0-beta.5`, with no "Update" button and no badge.
After a Safari download, the "downloaded from the Internet" box showed for beta.5 on the Mac mini, with the words in step 5 above.
The same person reports that the Documents and location prompts did not show on the Mac mini after the update.
We did not measure this on the MacBook.

### Update on Windows

Run the new installer. Do not uninstall first. It installs over the old beta in the same folder.
We installed `5.2.0-beta.4` over `5.2.0-beta.1`, and then `5.2.0-beta.5` over `5.2.0-beta.4`, with no installer windows (`/S`).
After the beta.4 update, the beta started, and its settings file still held the save folder and the window position.
After the beta.5 update, the settings file still held the save folder and the QDrive approval.
The installer replaced the old Start menu shortcuts with the ones named above.
After the beta.5 update, QDrive 1.4.0 was still active, and the test sign-in was still there.
The footer of the app shows the version. The version in the file's properties does not change between betas, so do not use it.
We have not seen the installer's own windows during an update.

### Update on Linux

Download the new `.AppImage`, run `chmod +x` on it as above, and start it.
Delete the old `.AppImage` when you no longer need it. Your settings stay in `~/.config/QGC-QDrive-Beta`.
We replaced beta.4's `.AppImage` with beta.5's on Ubuntu 24.04. We ran beta.5 from an unpacked copy of the `.AppImage`, because our test tool needs that.
The footer read `5.2.0-beta.5`, QDrive 1.4.0 was still active, and no notice showed.
We also started the packed beta.5 `.AppImage` for 25 seconds with no screen. It started and loaded QDrive.
We have not tested the QDrive sign-in across an update on Linux.

### Update on Android

Download the new `.apk` and open it, as in the Android install steps.
We installed beta.5's release build over beta.4's release build from a computer (`adb install -r`). It printed `Success`.
The app kept a setting we had changed (Speed set to Knots). The new version number is higher, and the signing key is the same.
No QDrive sign-in was on that tablet, so we do not know whether a sign-in stays after this update.
Earlier, we installed a debug build over another debug build, both with the beta's package name. The QDrive sign-in stayed after that update and after a restart. We did not confirm why.
We have not tested an update by opening the file in Chrome, so we have not seen the prompts Android shows.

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
