```bash
#!/usr/bin/env bash
# Rebuild libcamera with Pixel Slate camera support (hardware ISP).
# Needs the kernel argument iommu=pt on the tablet BEFORE any camera is used.
set -euo pipefail

PATCH_COMMIT=277793f4d740d14a9410e3dd613dfe551a056028
VERSION=$(rpm -q --qf '%{version}' libcamera)

dnf install -y git meson ninja-build gcc-c++ pkgconf-pkg-config libyaml-devel \
  openssl openssl-devel gnutls-devel systemd-devel libevent-devel gstreamer1-devel gstreamer1-plugins-base-devel \
  python3-pyyaml python3-ply python3-jinja2

work=$(mktemp -d)
git clone https://github.com/thewraith420/nocturne-ipu3-camera "$work/patch"
git -C "$work/patch" checkout "$PATCH_COMMIT"
git clone --depth 1 -b "v$VERSION" https://github.com/libcamera-org/libcamera "$work/src"
cd "$work/src"

# The software-ISP files are only for the fallback route, which we don't build.
git apply --exclude='src/libcamera/software_isp/*' "$work/patch/userspace/libcamera-nocturne-ipu3.patch"

meson setup build --prefix=/usr --libdir=lib64 --libexecdir=libexec --buildtype=release \
  -Dpipelines=ipu3,uvcvideo -Dipas=ipu3 -Dcam=enabled \
  -Dgstreamer=enabled -Dqcam=disabled -Ddocumentation=disabled -Dwerror=false
ninja -C build
meson install -C build --no-rebuild
rm -rf "$work"
```
