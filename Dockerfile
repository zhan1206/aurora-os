# ─────────────────────────────────────────────────────────────────────
#  AuroraOS Reproducible Build Environment
#  ─────────────────────────────────────────────────────────────────────
#  Usage:
#    docker build -t aurora-os .
#    docker run --rm -v "$(pwd)":/output aurora-os
#      -> builds inside the image at /aurora-os, then copies the ISO to
#         /output/os.iso; with the bind mount above that is ./os.iso on
#         the host.
#    docker run --rm aurora-os
#      -> same build, but the ISO is left at /output/os.iso inside the
#         (removed) container.  To keep it, either bind-mount /output as
#         above or use `docker cp <container>:/output/os.iso .`.
#
#  Reproducibility / pinning (FIXED (v4.6.0): RPT-§16.2):
#    The base image and the apt package set used to float on `ubuntu:24.04`
#    and the live archive, so two builds on different days could use
#    different compilers.  Both are now injectable:
#      * pin the base image by digest:
#          docker build \
#            --build-arg UBUNTU_IMAGE=ubuntu:24.04@sha256:<digest> .
#        (resolve once with: docker buildx imagetools inspect ubuntu:24.04)
#      * pin the package snapshot:
#          docker build --build-arg UBUNTU_SNAPSHOT=20241010T000000Z .
#        (any timestamp published at http://snapshot.ubuntu.com/ubuntu/)
#    With no build args the tags below are used, which is convenient but not
#    bit-reproducible; CI/release builds should pass both args.
#  ─────────────────────────────────────────────────────────────────────

ARG UBUNTU_IMAGE=ubuntu:24.04
FROM ${UBUNTU_IMAGE}

ARG UBUNTU_SNAPSHOT=""

# Prevent interactive prompts
ENV DEBIAN_FRONTEND=noninteractive

# Optionally point apt at a dated snapshot so package versions are pinned.
RUN if [ -n "$UBUNTU_SNAPSHOT" ]; then \
        for f in /etc/apt/sources.list /etc/apt/sources.list.d/*.sources; do \
            [ -f "$f" ] || continue; \
            sed -i \
                -e "s|http://archive.ubuntu.com/ubuntu|http://snapshot.ubuntu.com/ubuntu/${UBUNTU_SNAPSHOT}|g" \
                -e "s|http://security.ubuntu.com/ubuntu|http://snapshot.ubuntu.com/ubuntu/${UBUNTU_SNAPSHOT}|g" \
                -e "s|http://ports.ubuntu.com/ubuntu-ports|http://snapshot.ubuntu.com/ubuntu/${UBUNTU_SNAPSHOT}|g" \
                "$f"; \
        done; \
        echo "apt pinned to snapshot ${UBUNTU_SNAPSHOT}"; \
    fi

# Install the toolchain needed by the build (bare-metal cross compiler,
# GRUB/xorriso/mtools for the ISO, python3 for the embed/generator steps).
# FIXED (v4.6.0): RPT-§16.2 — removed qemu-system-x86/qemu-utils (~500 MB)
# and cmake: the container never runs QEMU and the tree has no CMake build.
# clang-tidy was likewise removed; only clang-format is used (format.sh).
# FIXED (v4.9.3): SQFS-DEP — `make iso` hard-depends on mksquashfs (the ISO
# carries build/aurora.sqfs as a Multiboot2 module), but squashfs-tools was
# absent from this list, so the documented `docker run ... aurora-os` command
# failed in scripts/build_squashfs_image.sh.
RUN apt-get update && apt-get install -y --no-install-recommends \
    gcc-x86-64-linux-gnu \
    binutils-x86-64-linux-gnu \
    xorriso \
    grub-pc-bin \
    grub-efi-amd64-bin \
    mtools \
    make \
    python3 \
    clang-format \
    squashfs-tools \
    && rm -rf /var/lib/apt/lists/*

# Set up cross-compiler symlinks
RUN ln -sf /usr/bin/x86_64-linux-gnu-gcc /usr/local/bin/x86_64-elf-gcc && \
    ln -sf /usr/bin/x86_64-linux-gnu-ld /usr/local/bin/x86_64-elf-ld && \
    ln -sf /usr/bin/x86_64-linux-gnu-objcopy /usr/local/bin/x86_64-elf-objcopy

# Build tree.  This is deliberately NOT /output: /output is the artifact
# drop point (see CMD below) and may be bind-mounted over the host
# directory, which must not hide the sources.
WORKDIR /aurora-os

# Copy project source
COPY . .

# Artifact drop point.  `docker run -v "$(pwd)":/output aurora-os`
# makes the command below write os.iso straight into the host directory.
RUN mkdir -p /output
VOLUME ["/output"]

# Default command: build the ISO, verify the bootable image is non-empty,
# then publish it to /output.
CMD ["sh", "-c", "make iso && test -s os.iso && cp -f os.iso /output/os.iso && ls -l /output/os.iso"]
