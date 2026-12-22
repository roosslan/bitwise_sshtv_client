# Bitwise SSHTV Client

A C++17 terminal-based SSH and SFTP client for Windows 10/11 x64 and Linux. The interface uses [magiblot Turbo Vision](https://github.com/magiblot/tvision), SSH and SFTP use libssh, and the embedded terminal uses libvterm.

![bw-sshtv.gif](assets/bw-sshtv.gif)

## Using the client

**Options → File manager** sets the local and remote directories to open in new file manager windows. Leave a path empty to use the last directory for that panel. Both settings belong to the TOML profile.

- **SSH connection** opens automatically at startup with the restored connection details. Choose **Connect** to start the session, or cancel and press **F2** to reopen the dialog. After signing in, press **F2** in the SSH terminal or choose **Session → SFTP file manager** to open SFTP on the same connection.
- **F4** loads a TOML profile and opens **SSH connection** with that profile's settings. **F6** saves the current profile. **Shift+F6** opens **Save profile as...**. In either profile dialog, click the arrow inside **File path** or press **Down** in that field to choose a recently loaded or saved profile. **Browse...** opens the standard Turbo Vision file dialog. In its file list, **Backspace** opens the parent directory. Saving uses the current host, port, user, and key path. At startup, the client restores the last named profile or the Host, User, Port, and private key path of the last connection entered without a saved profile.
- When an SSH server uses keyboard-interactive sign-in, the client shows its prompts in order and masks answers the server marks as hidden.
- **F12** opens the log. **Esc** closes the log and file preview.
- After an SSH connection drops, press **F1** in its terminal window to reconnect.
- When a remote application such as Midnight Commander enables mouse reporting, hold **Shift** and drag with the left mouse button to select terminal text locally.
- In dialog fields, **Ctrl+Insert** copies selected text and **Shift+Insert** pastes from the clipboard. Password fields allow pasting.
- **Options → Colors** opens the standard Turbo Vision palette editor. The terminal starts with RGB(0, 255, 0) text on black and honors colors set by remote applications.
- **Help → About...** shows the version and credits. **Help → License...** shows the project's license status.

In SFTP, local files are on the left and remote files are on the right. Both panels show names, sizes, and modification dates. SFTP remembers the last directory in each panel under `[sftp]` in the TOML profile. **Tab** switches panels, **Enter** opens a directory, **Ctrl+F7** opens a path, and **Insert** marks an item.

| Key | SFTP command |
| --- | --- |
| F3 | Preview a file |
| F4 | Edit with vi |
| F5 | Copy |
| F6 | Rename or move |
| F7 | Create a directory |
| F8 | Delete |
| F12 | Show log |
| F10 | Close SFTP |

Copy, move, and delete use marked items or the focused row. Local deletion uses the system Trash. Remote deletion asks for confirmation before removing items on the server. Copies run in the background and report filename conflicts. Local editing uses vi on PATH, with vim.exe as a fallback on Windows. Remote editing uses vi on the server.

Press **F2** from the file manager to open a fresh SSH terminal with the current login. **F5** copies to the other panel. **F6** accepts a new name to rename the item in its current panel or a destination path to move it to the other panel. The path starts with the opposite panel’s directory. Directory navigation remains available while transfers run, and the progress bar shows the current file's percentage.

After an interrupted SFTP upload or download, you can keep the `.bitwise-sshtv-part` file. Repeat the operation with the same source and destination to resume after the client compares the saved prefix with the source. If the partial file differs, it is kept unchanged. SCP and Shell Link do not resume partial transfers.

## SCP compatibility mode

Choose **Session → SCP file manager** after signing in to use the same two panels over the existing SSH connection. The SCP window lists the remote directory with `ls`, retrieves metadata with `stat`, and copies with the legacy SCP protocol. This mode requires a POSIX-style remote shell, GNU file utilities, and a remote `scp` executable. SFTP remains the default.


## Shell Link (FISH)

Choose **Session → Shell link file manager** after signing in. The shared file manager uses FISH commands and shell utilities over SSH exec channels on the existing connection. It supports browsing, viewing, copying in both directions, renaming, creating directories, and deletion. The host needs a POSIX-style shell and GNU file utilities. An SFTP subsystem or remote SCP executable is unnecessary.

## Profiles, algorithms, and port forwarding

On the first connection, the client displays the server key's SHA-256 fingerprint. Confirmed keys are stored in the libssh known_hosts file. Passwords are entered interactively. The optional identity field stores the path to a private key.

**Options** contains **Key exchange**, **Host key**, **Encryption**, **Data integrity**, and **Compression**. **Space** toggles an algorithm, **Up** and **Down** set preference order, and **Reset** restores libssh defaults. Saving a profile writes all explicitly selected groups to the TOML `[algorithms]` table in preference order. An empty selection uses the defaults for that group. Available algorithms depend on the libssh build.

Use **Options → Proxy...** to enable an HTTP CONNECT or SOCKS5 proxy for new SSH
connections. Leave the credentials empty for a proxy with no authentication.
HTTP uses Basic authentication and SOCKS5 uses username/password authentication.
The profile stores these settings in `[proxy]`, including the proxy password as
plain text if supplied. Building the client requires libssh 0.10 or later.

Use **Session → Edit port forwardings** to add rules. Choose **Server2client** or **Client2server** in the Direction dropdown. **OK** in the main Port forwardings dialog applies the rules and starts the listeners over a separate SSH session. Confirm an empty rule list or close the listener window to stop forwarding. Save the profile to keep the rules in TOML. S2C requires permission for remote forwarding on the server. New listeners default to 127.0.0.1.

```toml
host = 'server.example.net'
user = 'admin'
port = 22
identity = ''

[algorithms]
key_exchange = ['curve25519-sha256', 'curve25519-sha256@libssh.org']
host_key = ['ssh-ed25519']
encryption = ['aes256-ctr', 'aes128-ctr']
data_integrity = ['hmac-sha2-256']
compression = ['none', 'zlib@openssh.com']

[[forwardings]]
direction = 'C2S'
listen_host = '127.0.0.1'
listen_port = 8080
target_host = 'internal.example.net'
target_port = 80

[[forwardings]]
direction = 'S2C'
listen_host = '127.0.0.1'
listen_port = 9090
target_host = '127.0.0.1'
target_port = 3000
```

## Building

On both Windows and Linux, CMake fetches the pinned Turbo Vision source from the [ru1la/tvision fork](https://gitlab.com/ru1la/tvision) of [magiblot/tvision](https://github.com/magiblot/tvision). The pinned revision is `b5fc1e50dcc2da062d72f43eb3662894d25aaf30`. To supply a local checkout, pass `-DTVISION_SOURCE_DIR=/path/to/tvision` to CMake. CMake also fetches libvterm and fetches toml++ when it cannot find a system package.

### Windows 10/11 x64

Install Visual Studio 2022 with the C++ workload and Windows SDK, CMake, Git, and vcpkg. Keep the automatic Turbo Vision download or add `-DTVISION_SOURCE_DIR=C:/path/to/tvision` to the configure command below.

```powershell
vcpkg install 'libssh[zlib]:x64-windows-static-md' tomlplusplus:x64-windows-static-md
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DCMAKE_TOOLCHAIN_FILE=C:/path/to/vcpkg/scripts/buildsystems/vcpkg.cmake -DVCPKG_TARGET_TRIPLET=x64-windows-static-md
cmake --build build --config Release
.\build\Release\bitwise_sshtv.exe
```

Local distributable builds can be kept in the Git-ignored `bin/` directory.

### Ubuntu, Debian, and CentOS Stream

Keep the automatic Turbo Vision download or add `-DTVISION_SOURCE_DIR=/path/to/tvision` to the configure command below. Turbo Vision uses ncurses on Linux.

Ubuntu 24.04 LTS or later, or Debian 12 or later:

```sh
sudo apt update
sudo apt install build-essential ca-certificates cmake dpkg-dev git pkg-config \
    libncurses-dev libssh-dev libtomlplusplus-dev libglib2.0-dev
```

CentOS Stream 9 or later:

```sh
sudo dnf install gcc gcc-c++ cmake git pkgconf-pkg-config ncurses-devel libssh-devel glib2-devel
```

Enable CRB if your CentOS Stream repository configuration requires it for development packages. Then configure and build:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
./build/bitwise_sshtv
```

To package and install on Ubuntu or Debian:

```sh
cpack --config build/CPackConfig.cmake -G DEB -B build/deb
sudo apt install ./build/deb/bitwise-sshtv_*.deb
bitwise_sshtv
```

CPack derives runtime dependencies from the compiled executable. Build the package
on the distribution and architecture where it will be installed. For a direct
installation on Linux, use `sudo cmake --install build --component BitwiseSSHTVRuntime`.

## Application settings

`sshtv.toml` next to the executable stores the last profile, profile history,
last connection fields, and the size and position of the classic Windows console.
If the executable directory is read-only, the client can save the file in its
per-user settings directory. On first use, it imports settings from the older
individual files. Server profiles and the optional activity log are separate files.

## CI builds and releases

GitLab CI builds the Linux executable on push in the `debian-build` job. Assign the
`debian-12` tag to the Debian 12 project runner, use the Shell executor, and install
the Debian build dependencies listed above on the runner host. Download
`bitwise_sshtv` from the job artifacts.

GitHub Actions and GitLab CI run `ci/build-windows.ps1` on push. The script builds a Windows x64 client and creates a single-file installer using [cabxp64_installer](https://github.com/roosslan/cabxp64_installer) v1.0.0 and `installer/bitwise_sshtv.xsp`. Both platforms publish a job artifact. GitHub also publishes both the installer and an installer-free portable CAB under Releases on branch pushes. Builds from `trunk` are releases and builds from other branches are prereleases.

The minor version is the base minor in `CMakeLists.txt` plus the platform's run number, and the patch is zero. With a base of 3.1.0, runs numbered 1 and 2 produce 3.2.0 and 3.3.0. A rerun keeps the same version. GitHub and GitLab have independent counters.

GitHub uses `windows-2022` and GitLab.com uses `saas-windows-medium-amd64`. For a self-hosted GitLab Windows runner, update the tag in `.gitlab-ci.yml`. The runner needs Git, PowerShell 7, CMake, and Visual Studio 2022 with the C++ workload and Windows SDK.
