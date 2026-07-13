# Zed Usage

This template includes a minimal Zed setup for ESP-IDF projects:

```text
.zed/settings.json
.clangd
```

Espressif `clangd` is installed in the container image through ESP-IDF's optional `esp-clang` toolchain. After `idf.py build`, ESP-IDF generates `build/compile_commands.json`; `.clangd` points clangd at that build database.

If Zed cannot find ESP-IDF headers, first build the project inside the container, then restart the language server or reopen the project.

## Project Location

If the ESP-IDF project is created at the repository root, keep `.clangd` at the root.

If the ESP-IDF project is created in a nested folder such as `app/`, copy or move `.clangd` into that folder:

```text
app/.clangd
```

This matters because the template uses:

```yaml
CompileFlags:
  CompilationDatabase: build
```

So clangd expects the build database at `build/compile_commands.json` relative to the folder containing `.clangd`.

## ESP Clangd

Use Espressif `clangd`, not Ubuntu `clangd`, for ESP-IDF projects. The container symlinks ESP-IDF's installed `clangd` to `/usr/local/bin/clangd`, and Zed points at that absolute path so it does not depend on shell `PATH` resolution.

Zed starts clangd with `--query-driver` so clangd is allowed to ask the ESP GCC toolchains for their built-in system include paths, including newlib headers such as `stdio.h`. This is a clangd process argument, so it belongs in `.zed/settings.json`, not in `.clangd`.

Keep this in `.zed/settings.json`:

```json
{
	"lsp": {
		"clangd": {
			"binary": {
				"path": "/usr/local/bin/clangd",
				"arguments": [
					"--query-driver=/opt/esp/tools/xtensa-esp-elf/**/bin/xtensa-esp*-elf-gcc,/opt/esp/tools/riscv32-esp-elf/**/bin/riscv32-esp-elf-gcc"
				]
			}
		}
	}
}
```

Espressif `clangd` understands ESP targets, but a few GCC-only optimization/code-generation flags still need to be removed for editor analysis. Keep this in `.clangd`:

```yaml
CompileFlags:
  CompilationDatabase: build
  Remove:
    - -fno-shrink-wrap
    - -fstrict-volatile-bitfields
    - -fno-tree-switch-conversion
    - -fzero-init-padding-bits=all
    - -fno-malloc-dce
```

This only changes how clangd analyzes files in the editor. It does not change the ESP-IDF build, which still uses the generated ESP GCC compile commands.

To verify clangd inside the container from a root-level ESP-IDF project:

```bash
clangd --query-driver=/opt/esp/tools/xtensa-esp-elf/**/bin/xtensa-esp*-elf-gcc,/opt/esp/tools/riscv32-esp-elf/**/bin/riscv32-esp-elf-gcc --check=main/main.c --log=verbose
```

For a nested `app/` project:

```bash
cd /workspaces/my_repo/app
clangd --query-driver=/opt/esp/tools/xtensa-esp-elf/**/bin/xtensa-esp*-elf-gcc,/opt/esp/tools/riscv32-esp-elf/**/bin/riscv32-esp-elf-gcc --check=main/app.c --log=verbose
```

Use the actual source file path if your project uses a different name. The expected result is:

```text
All checks completed, 0 errors
```

If Zed reports that `/usr/local/bin/clangd` does not exist, it is using an old container. Remove the old container and reopen the folder so Zed rebuilds from the current `.devcontainer/Dockerfile`.
