# Installer

Lists the app packages (`.nxpkg`) in `/Users/Shared` and
`/Users/Shared/Downloads` and asks the desktop to install the one you pick.

The Installer cannot install anything itself: `/Applications` is writable
by system processes only. It sends NXBus INVOKE `install` with the package
path; the desktop reads the package, checks it and its signature against
the trusted keys in `/System/Library/Keys/packages`, asks you in a dialog
the Installer cannot click, and installs it as `/Applications/Name.app`.
Every step is logged to `/Library/Logs/install.log`.

Packages are checked here with the same SDK code (`sdk/nxpkg`,
`nxapp_check_package`) so the list shows the app name and version, or why
a package is damaged. A damaged package can still be sent: the desktop
refuses it and says why.

```bash
make              # bin/installer (needs gui/nxrender_c and sdk/nxbus)
make app-check    # check this folder as a bundle
```

Installed on the image as `/apps/Installer` (`config/image-apps.list`).
To try it with test packages:

```bash
scripts/make_test_packages.sh /tmp/pkgs
NEOLYX_TEST_PACKAGES=/tmp/pkgs ./rebuild_image.sh
```

Format and install rules: `System/Library/Specs/nxpkg.md`.
