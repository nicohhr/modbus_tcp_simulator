# Development Workflow

## Start The Container

Open the folder with a devcontainer-compatible editor or tool. The container builds from `.devcontainer/Dockerfile` and mounts the opened folder into `/workspaces/<project-name>`.

The Dockerfile uses `espressif/idf:latest`, which tracks the ESP-IDF `master` branch. Rebuild with a clean image pull when you want to ensure the local container uses the newest published image.

The template starts without ESP-IDF project files. Create the real project at the root or inside a subfolder such as `app/`.

## Initialize At The Root

Use this layout when the repository is the ESP-IDF project:

```text
my_project/
├── .devcontainer/
├── .zed/
├── .clangd
├── CMakeLists.txt
└── main/
```

Create root `CMakeLists.txt`:

```cmake
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(your_project_name)
```

Create `main/CMakeLists.txt`:

```cmake
idf_component_register(SRCS "main.c"
                    INCLUDE_DIRS ".")
```

Create `main/main.c`:

```c
#include <stdio.h>

void app_main(void)
{
    printf("app started\n");
}
```

Configure the target:

```bash
idf.py set-target esp32s3
```

Use a different target if your board is not an ESP32-S3.

## Initialize In `app/`

Use this layout when the repository has docs, scripts, or multiple projects and the ESP-IDF app should be nested:

```text
my_repo/
├── .devcontainer/
├── .zed/
├── app/
│   ├── .clangd
│   ├── CMakeLists.txt
│   └── main/
└── docs/
```

Copy or move `.clangd` into `app/.clangd`, then create the ESP-IDF project files under `app/`.

Run ESP-IDF commands from `app/`:

```bash
cd /workspaces/my_repo/app
idf.py set-target esp32s3
```

## Build

Run from the ESP-IDF project root inside the container:

```bash
idf.py build
```

The build generates `build/compile_commands.json`, which Espressif `clangd` uses for editor diagnostics, completion, include paths, and defines. If Zed shows stale diagnostics after changing `CMakeLists.txt`, `sdkconfig`, components, or target, rebuild and restart the language server.

## Configure

```bash
idf.py menuconfig
```

## Flash

On Linux, with the device connected and visible inside the container:

```bash
idf.py -p /dev/ttyACM0 flash
```

or:

```bash
idf.py -p /dev/ttyUSB0 flash
```

If available, prefer a stable `/dev/serial/by-id/...` path instead of hardcoding `ttyACM0` or `ttyUSB0`.

The devcontainer keeps flashing available after unplug/replug by adding the host serial device group to the non-root container user. This template currently uses `985` because that is the serial-device group ID on the host where it was created:

```json
"SERIAL_GID": "985"
"--group-add=985"
```

The group ID is host-specific. On Arch Linux it is commonly `uucp`; on Debian/Ubuntu it is commonly `dialout`. The Dockerfile creates a matching `host-serial` group inside the image so terminals do not warn about an unknown group ID.

To find the right group ID for your host, connect the board and check the serial device:

```bash
ls -l /dev/ttyACM* /dev/ttyUSB* 2>/dev/null
```

Use the numeric group shown by `ls`, or resolve common serial groups with `getent group uucp` or `getent group dialout`. If your host uses a different ID, update both `SERIAL_GID` and `--group-add` in `.devcontainer/devcontainer.json` to the same value.

The devcontainer also runs this on start as a fallback for currently connected devices:

```bash
sudo chmod a+rw /dev/ttyACM* /dev/ttyUSB* 2>/dev/null || true
```

The fallback alone does not survive unplug/replug because Linux recreates the device node.

## Monitor

```bash
idf.py -p /dev/ttyACM0 monitor
```

Exit monitor with `Ctrl+]`.

## Rebuild The Container

Rebuild the container after changing `.devcontainer/Dockerfile` or `.devcontainer/devcontainer.json`.

Because the base image uses the rolling `latest` tag, rebuild with your editor's no-cache/pull option or run `docker pull espressif/idf:latest` first when you need to refresh ESP-IDF. Pin `DOCKER_TAG` to a release such as `v6.0.2` if reproducible builds are more important than automatically following `master`.

The image installs ESP-IDF's optional `esp-clang` toolchain and symlinks its `clangd` to `/usr/local/bin/clangd`. Zed points at that absolute path in `.zed/settings.json`.

After rebuilding, verify the editor language server uses Espressif clangd:

```bash
which clangd
clangd --version
```

The path should point to `/usr/local/bin/clangd`, and the version output should say `Espressif clangd`.

If the editor is still attached to an old container, remove the old containers and reopen the folder so it creates a clean one from the updated Dockerfile:

```bash
docker ps -a
docker rm -f <container-id-or-name>
docker container prune -f
```

## Stop The Container

```bash
docker ps
docker stop <container-id-or-name>
```

## References

- [ESP-IDF Docker Image](https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-guides/tools/idf-docker-image.html)
- [ESP-IDF VS Code Docker Container](https://docs.espressif.com/projects/vscode-esp-idf-extension/en/latest/additionalfeatures/docker-container.html)
