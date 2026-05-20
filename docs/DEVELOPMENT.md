# Development Workflow

## Start The Container

Open the ESP-IDF app folder with a devcontainer-compatible editor or tool. The container builds from `.devcontainer/Dockerfile` and mounts the opened folder into `/workspaces/<project-name>`.

## Initialize A New Project

If the opened folder does not already contain an ESP-IDF project, create the project files directly in that folder. Do not run `idf.py create-project <name>` from inside the app folder because it creates a nested project directory.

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

Then configure the target:

```bash
idf.py set-target esp32s3
```

Use a different target if your board is not an ESP32-S3.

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
idf.py -p /dev/ttyUSB0 flash
```

If multiple boards are connected, do not assume the USB port number is stable. Add a project-specific helper script that identifies boards by serial number or MAC address.

## Monitor

```bash
idf.py -p /dev/ttyUSB0 monitor
```

Exit monitor with `Ctrl+]`.

## Rebuild The Container

Rebuild the container after changing `.devcontainer/Dockerfile` or `.devcontainer/devcontainer.json`.

The image installs ESP-IDF's optional `esp-clang` toolchain and symlinks its `clangd` to `/usr/local/bin/clangd`. Zed also points at that absolute path in `.zed/settings.json`.

After rebuilding, verify the editor language server uses Espressif clangd:

```bash
which clangd
clangd --version
```

The path should point to `/usr/local/bin/clangd`, and the version output should say `Espressif clangd`.

If Zed is still attached to an old container, remove the old containers and reopen the folder so Zed creates a clean one from the updated Dockerfile:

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
