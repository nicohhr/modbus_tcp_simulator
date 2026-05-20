# ESP-IDF Devcontainer Template

This template provides a Docker-based ESP-IDF development environment using the official `espressif/idf` image.

It intentionally starts with no ESP-IDF project files. Use it as tooling first, then create the ESP-IDF project where you want it.

## Template Contents

```text
container-idf/
├── .devcontainer/
│   ├── devcontainer.json
│   └── Dockerfile
├── .zed/
│   └── settings.json
├── .clangd
└── docs/
```

The template does not include:

```text
CMakeLists.txt
main/
sdkconfig
build/
managed_components/
```

Those are created by ESP-IDF for each real project.

## Container Mount

The devcontainer mounts the local folder you opened into the container:

```json
"workspaceMount": "source=${localWorkspaceFolder},target=/workspaces/${localWorkspaceFolderBasename},type=bind",
"workspaceFolder": "/workspaces/${localWorkspaceFolderBasename}"
```

Example:

```text
host:      /home/nico/workspaces/mks/my_project
container: /workspaces/my_project
```

`/workspaces` is just the standard devcontainer location inside Docker. It does not need to match your host path.

## Create A Project At The Root

Recommended for simple ESP-IDF applications:

```text
my_project/
├── .devcontainer/
├── .zed/
├── .clangd
├── CMakeLists.txt
└── main/
    ├── CMakeLists.txt
    └── main.c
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

Then run inside the container:

```bash
idf.py set-target esp32s3
idf.py menuconfig
idf.py build
```

Use a different target if your board is not an ESP32-S3.

## Create A Nested Project

If you want the ESP-IDF application inside a subfolder such as `app/`, create the project files there and run ESP-IDF commands from that folder:

```text
my_repo/
├── .devcontainer/
├── .zed/
├── app/
│   ├── .clangd
│   ├── CMakeLists.txt
│   └── main/
│       ├── CMakeLists.txt
│       └── app.c
└── docs/
```

For this layout, copy or move `.clangd` into `app/.clangd` so `CompilationDatabase: build` points at `app/build`.

Run commands from the nested project root:

```bash
cd /workspaces/my_repo/app
idf.py set-target esp32s3
idf.py build
```

## Linux Flashing

The container mounts `/dev` and runs privileged so Linux serial devices are visible. The devcontainer also runs this on start:

```bash
sudo chmod a+rw /dev/ttyACM* /dev/ttyUSB* 2>/dev/null || true
```

This avoids common serial group mismatches between host Linux and the container.

Flash with the detected device:

```bash
idf.py -p /dev/ttyACM0 flash
```

If available, prefer the stable by-id path:

```bash
idf.py -p /dev/serial/by-id/<your-board-id> flash
```

## Notes

- The container runs as `ubuntu` with UID/GID `1000` so generated files are not root-owned in the bind-mounted workspace.
- The container includes Espressif `clangd` from the optional `esp-clang` toolchain for Zed/editor language-server support.
- `idf.py build` generates `build/compile_commands.json`, which clangd uses for ESP-IDF include paths and defines.
- `/dev` is mounted and the container runs privileged so Linux serial devices can be used for flashing.

## References

- [ESP-IDF Docker Image](https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-guides/tools/idf-docker-image.html)
- [ESP-IDF VS Code Docker Container](https://docs.espressif.com/projects/vscode-esp-idf-extension/en/latest/additionalfeatures/docker-container.html)
