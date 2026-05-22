# Keep the ESP-IDF base image version explicit so tool versions are reproducible.
ARG DOCKER_TAG=v5.5.3
FROM espressif/idf:${DOCKER_TAG}

ARG USERNAME=ubuntu
ARG USER_UID=1000
ARG USER_GID=1000
ARG SERIAL_GID=985

# Use a UTF-8 locale and expose IDF_PATH for tools that do not source export.sh.
ENV LC_ALL=C.UTF-8
ENV LANG=C.UTF-8
ENV IDF_PATH=/opt/esp/idf

# Install small host utilities used for serial access, terminals, and project tooling.
# Do not install distro clangd here; ESP targets need Espressif's clangd build below.
RUN apt-get update -y && apt-get install -y --no-install-recommends \
    git \
    minicom \
    python3-serial \
    screen \
    sudo \
    udev \
    usbutils \
    && rm -rf /var/lib/apt/lists/*

# Match the host UID/GID so files created in the bind-mounted workspace are not root-owned.
# Name the host serial group GID so shells do not warn about an unknown supplementary group.
RUN if ! id -u "${USERNAME}" >/dev/null 2>&1; then \
        if ! getent group "${USER_GID}" >/dev/null; then groupadd --gid "${USER_GID}" "${USERNAME}"; fi; \
        useradd --uid "${USER_UID}" --gid "${USER_GID}" -m -s /bin/bash "${USERNAME}"; \
    fi \
    && if ! getent group "${SERIAL_GID}" >/dev/null; then groupadd --gid "${SERIAL_GID}" host-serial; fi \
    && SERIAL_GROUP="$(getent group "${SERIAL_GID}" | cut -d: -f1)" \
    && usermod -aG "dialout,sudo,${SERIAL_GROUP}" "${USERNAME}" \
    && echo "${USERNAME} ALL=(ALL) NOPASSWD:ALL" > "/etc/sudoers.d/${USERNAME}" \
    && chmod 0440 "/etc/sudoers.d/${USERNAME}"

# Install Espressif's LLVM/clangd toolchain and expose clangd/clang on stable paths.
# Zed points at /usr/local/bin/clangd so it does not depend on shell PATH ordering.
RUN python /opt/esp/idf/tools/idf_tools.py install esp-clang \
    && ESP_CLANG_BIN="$(find /opt/esp/tools/esp-clang -path '*/esp-clang/bin' -type d | sort | tail -n 1)" \
    && ln -sf "${ESP_CLANG_BIN}/clangd" /usr/local/bin/clangd \
    && ln -sf "${ESP_CLANG_BIN}/clang" /usr/local/bin/clang

# Source ESP-IDF automatically for interactive shells opened in the container.
RUN echo "source /opt/esp/idf/export.sh > /dev/null 2>&1" >> /root/.bashrc \
    && echo "source /opt/esp/idf/export.sh > /dev/null 2>&1" >> "/home/${USERNAME}/.bashrc" \
    && chown "${USER_UID}:${USER_GID}" "/home/${USERNAME}/.bashrc"

# Let devcontainer/Zed choose the process command instead of inheriting image entrypoints.
ENTRYPOINT []

# Default command for manual `docker run` usage.
CMD ["/bin/bash"]
