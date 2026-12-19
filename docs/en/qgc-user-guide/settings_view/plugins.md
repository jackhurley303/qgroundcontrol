# Plugins

A plugin adds features to _QGroundControl_, such as a panel in the Fly View or a page of its own. The **Plugins**
page lists the installed plugins. Use it to install, enable, disable and remove them.

To install plugins from a plugin catalog, see [Plugin Catalog](plugin_catalog.md).

Plugins run on Windows, macOS, Linux and Android. On other platforms the page shows
**This platform does not load plugins.**

## Installed Plugins

Each row shows one plugin:

- **Name, version and vendor**, then a short description.
- **Tier, source and status.** The tier says how the plugin is built. The source is **Installed** for a plugin
  installed from a package file, **Development build** for a library copied into the plugins folder, or **Bundled**
  for a plugin shipped with _QGroundControl_. The status is **Active**, **Disabled**, a request for approval, or the
  reason the plugin did not run.
- An active plugin with a binary also shows when it was built, or **Build unknown**. Hover over that line to see the
  full build marker.

### Approve a Plugin

A plugin that you copy into the plugins folder does not run until you approve it. It shows an **Enable** button.
Click it to approve the plugin and start it. A plugin that changed on disk since you approved it also shows
**Enable**, and needs approval again. A plugin that you install with **Install plugin…** is approved at once.

A plugin shipped with _QGroundControl_ does not need approval.

### Enable or Disable a Plugin

Use the switch on the right of a row. A plugin starts at once when you enable it, and stops when you disable it.
When a plugin stops, its Fly View and Plan View panels close. A panel that you opened in its own window also closes
when any plugin starts or stops.

If _QGroundControl_ crashed while it loaded a plugin, the next start does not load that plugin. Its status is
**Quarantined**, and the top of the page names it. To retry, turn the plugin's switch off and then on. The plugin may
then ask for approval again.

### Install a Plugin

1. Click **Install plugin…**.
2. Select a plugin package file (`*.qgcplugin`).

_QGroundControl_ checks the package, then installs it into the plugins folder. A package with the same id as an
installed plugin replaces that plugin. If the install fails, the old version stays in place and a message shows the
reason.

On Windows, a plugin that ran since _QGroundControl_ started may not be replaced or removed. The message then says
that the installed package could not be moved, or could not be removed. Disable the plugin, restart
_QGroundControl_, and try again.

### Remove a Plugin

Click **Remove** and confirm. This deletes the plugin from disk. **Remove** shows for a plugin that has its own
folder in the plugins folder, such as a plugin installed from a package file.

## Plugins Folder

_QGroundControl_ keeps installed plugins in a folder for each user:

- **Windows:** `%APPDATA%/QGroundControl/QGroundControl/plugins/`
- **macOS:** `~/Library/Application Support/QGroundControl/QGroundControl/plugins/`
- **Linux:** `~/.local/share/QGroundControl/QGroundControl/plugins/`

A daily build uses `QGroundControl Daily` in place of the second `QGroundControl`.
