# ESP-IDF Devcontainer Template

This template provides a Docker-based ESP-IDF development environment using the official `espressif/idf` image.

## Project Root

The application folder is the ESP-IDF project root. Put `.devcontainer/` beside the normal ESP-IDF files:

```text
your-project/
├── .devcontainer/
│   ├── devcontainer.json
│   └── Dockerfile
├── .zed/
│   └── settings.json
├── .clangd
├── CMakeLists.txt
├── main/
│   ├── CMakeLists.txt
│   └── main.c
├── components/
├── sdkconfig
└── build/
```

Do not create a nested `project/` or `app/` folder unless your application is actually inside it.

## Container Mount

The devcontainer mounts the local folder you opened into the container:

```json
"workspaceMount": "source=${localWorkspaceFolder},target=/workspaces/${localWorkspaceFolderBasename},type=bind",
"workspaceFolder": "/workspaces/${localWorkspaceFolderBasename}"
```

Example:

```text
host:      /home/nico/workspaces/mks/mqtt_simulator
container: /workspaces/mqtt_simulator
```

`/workspaces` is just the standard devcontainer location inside Docker. It does not need to match your host path.

## Initialize A Project

1. Copy `.devcontainer/`, `.zed/`, and `.clangd` into the ESP-IDF app folder.
2. Open that app folder with your editor's devcontainer/container workflow.
3. If the folder does not already contain an ESP-IDF project, create the minimal project files in that same folder. Do not run `idf.py create-project <name>` from inside the app folder because it creates a nested project directory.

Root `CMakeLists.txt`:

```cmake
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(your_project_name)
```

`main/CMakeLists.txt`:

```cmake
idf_component_register(SRCS "main.c"
                    INCLUDE_DIRS ".")
```

`main/main.c`:

```c
#include <stdio.h>

void app_main(void)
{
    printf("app started\n");
}
```

4. Inside the container, run:

```bash
idf.py set-target esp32s3
idf.py menuconfig
idf.py build
```

Use a different target if your board is not an ESP32-S3.

## Notes

- The container includes Espressif `clangd` from the optional `esp-clang` toolchain for Zed/editor language-server support.
- `idf.py build` generates `build/compile_commands.json`, which clangd uses for ESP-IDF include paths and defines.
- `/dev` is mounted and the container runs privileged so Linux serial devices can be used for flashing.
- If USB device names can change, prefer project helper scripts that detect boards instead of hardcoding `/dev/ttyUSB0`.

## References

- [ESP-IDF Docker Image](https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-guides/tools/idf-docker-image.html)
- [ESP-IDF VS Code Docker Container](https://docs.espressif.com/projects/vscode-esp-idf-extension/en/latest/additionalfeatures/docker-container.html)
