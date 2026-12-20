# Plugin Catalog

A plugin catalog lists plugins that you can download and install. The **Browse** section of the
**Plugins** page shows the catalog, and installs or updates its plugins. The [Plugins](plugins.md) page covers the
plugins that are already installed.

## Catalog URL

The **Catalog URL** field holds the address of the catalog's `index.json` file. It must start with `https://`, or
name a file on this computer. Leave it empty to turn the catalog off. _QGroundControl_ reads a new address when you
press **Enter** or leave the field. If a read fails, correct the address and press **Enter**.

## Plugin Cards

Each card shows one plugin: its name, author, tier and version, and a short summary.

- **Open source** links to the plugin's source code. **Closed source** means that its source code is not public.
- **Verified** means that a catalog maintainer reviewed the version on offer. **Not verified** means that nobody did.
- **not compatible with this version** means that no version of the plugin runs on this _QGroundControl_.

Click **Details** to see the description, the release notes, the license, the links and any screenshots.

## Install or Update a Plugin

1. Click **Install**, or **Update** for a plugin that you installed earlier.
2. Read the dialog. It says what kind of code the plugin runs, who wrote it, and whether a maintainer verified it.
3. Click **OK** to install the plugin.

_QGroundControl_ downloads the package and checks it against the catalog before it installs it. A new plugin starts
at once. An update usually waits for the next start of _QGroundControl_. If the new plugin cannot run on this
_QGroundControl_, the install reports a failure and says why.

The **Installed** section also shows **Update available** under a plugin that has a newer version in the catalog,
with an **Update** button. The catalog updates only a plugin installed from a package file, never a bundled plugin
or a development build.

On iOS you can browse the catalog, but not install plugins from it.
