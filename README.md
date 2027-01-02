<img src="https://avatars.githubusercontent.com/u/53193414?s=200&v=4" alt="logo" width="200" height="200" align="right">

# Broadcom BCM685xx · ImmortalWrt 6.18

基于 [crysister/bcm685xx-immortalwrt](https://github.com/crysister/bcm685xx-immortalwrt/tree/5713092dfaddb4d846e81953cef1e2cbc6f3c96c)
的完整源码树，内核 **Linux 6.18.64**。在同一套 `target/linux/bcmbca` 中维护两种架构。

| 设备 | SoC / 子目标 | `configs/` 预设 | 构建时使用的 DTS 名 |
|---|---|---|---|
| [烽火 HG3142F](target/linux/bcmbca/README.hg3142f.md) | BCM68552 / `armv7` | `fiberhome-hg3142f.config` | `bcm6855-fiberhome-hg3142f` |
| 天翼 TEWA-1108V | BCM68560 / `generic` | `bcm685xx.config` | `bcm6856-tianyi-tewa-1108v` |
| 烽火 HG5382A3 | BCM68560 / `generic` | `fiberhome-hg5382a3.config` | `bcm6856-fiberhome-hg5382a3` |
| 索尼 NSD-G3000T | BCM68580 / `generic` | `sony-g3000t.config` | `bcm6858-sony-g3000t` |

**HG3142F 仅提供内置 initramfs 的独立 FIT。** [Actions #120](https://github.com/hanlihanshaobo/HG3142F-openwrt/actions/runs/53224654415)
已在实机上通过串口内存启动、UBIFS 文件引导、普通重启和断电冷启动。
[查看实测与限制](target/linux/bcmbca/README.hg3142f.md#ci-120)：仅 CPU0 在线，支持单个已协商千兆的 GPHY。

原厂 U-Boot 负责加载 FIT，Linux 6.18 禁用 NAND。禁止覆盖 bootfs 或用 `sysupgrade` 刷入。
管理地址 `192.168.1.1`，用户 `root`，在串口运行 `cat /tmp/hg618-password` 查看本次启动的密码。
即使 FIT 存在 Flash 上，配置和密码仍会随重启重置。上游 ARM64 刷机说明不适用。

### 构建

[GitHub Actions](https://github.com/hanlihanshaobo/HG3142F-openwrt/actions/workflows/build-openwrt.yml)
→ **Run workflow**，填写上表中的 DTS 名。也可在 Linux 下从仓库根目录执行：

```sh
./scripts/feeds update -a
./scripts/feeds install -a
bash scripts/bcmbca-config.sh bcm6855-fiberhome-hg3142f
make download -j8
make -j"$(nproc)"
```

固件在 `bin/targets/bcmbca/<子目标>/`。HG3142F 可用 `bash scripts/check-hg3142f.sh` 核对 FIT、
设备树、内核配置和内置文件清单。旧版 OpenWrt 6.18.60 的实机记录见
[CI #117 归档](https://github.com/hanlihanshaobo/HG3142F-openwrt/tree/archive/openwrt-6.18-ci117)。

- [新机型适配：BCM6856 / BCM6858 仅新增 DTS 的条件和示例](target/linux/bcmbca/ADDING-BOARDS.md)
- [上游 ARM64 驱动与固件说明](README.bcm685xx.zh-CN.md) · [English](README.bcm685xx.md)

---

## Project ImmortalWrt（上游通用说明）

ImmortalWrt is a fork of [OpenWrt](https://openwrt.org), with more packages ported, more devices supported, default optimized profiles and localization modifications for mainland China users.<br/>
Compared to upstream, we allow to use (non-upstreamable) modifications/hacks to provide better feature/performance/support.

通用镜像默认地址为 http://192.168.1.1 或 http://immortalwrt.lan，用户名 `root`。HG3142F 使用上文的串口取密方式。

## Download
Built firmware images are available for many architectures and come with a package selection to be used as WiFi home router. To quickly find a factory image usable to migrate from a vendor stock firmware to ImmortalWrt, try the *Firmware Selector*.

- [ImmortalWrt Firmware Selector](https://firmware-selector.immortalwrt.org/)

If your device is supported, please follow the **Info** link to see install instructions or consult the support resources listed below.

## Development
To build your own firmware you need a GNU/Linux, BSD or macOS system (case sensitive filesystem required). Cygwin is unsupported because of the lack of a case sensitive file system.<br/>

  ### Requirements
  To build with this project, Debian 11 is preferred. And you need use the CPU based on AMD64 architecture, with at least 4GB RAM and 25 GB available disk space. Make sure the __Internet__ is accessible.

  The following tools are needed to compile ImmortalWrt, the package names vary between distributions.

  - Here is an example for Debian/Ubuntu users:<br/>
    - Method 1:
      <details>
        <summary>Setup dependencies via APT</summary>

        ```bash
        sudo apt update -y
        sudo apt full-upgrade -y
        sudo apt install -y ack antlr3 asciidoc autoconf automake autopoint binutils bison build-essential \
          bzip2 ccache clang cmake cpio curl device-tree-compiler ecj fastjar flex gawk gettext gcc-multilib \
          g++-multilib git gnutls-dev gperf haveged help2man intltool lib32gcc-s1 libc6-dev-i386 libelf-dev \
          libglib2.0-dev libgmp3-dev libltdl-dev libmpc-dev libmpfr-dev libncurses-dev libpython3-dev \
          libreadline-dev libssl-dev libtool libyaml-dev libz-dev lld llvm lrzsz mkisofs msmtp nano \
          ninja-build p7zip p7zip-full patch pkgconf python3 python3-pip python3-ply python3-docutils \
          python3-pyelftools qemu-utils re2c rsync scons squashfs-tools subversion swig texinfo uglifyjs \
          upx-ucl unzip vim wget xmlto xxd zlib1g-dev zstd
        ```
      </details>
    - Method 2:
      ```bash
      sudo bash -c 'bash <(curl -s https://build-scripts.immortalwrt.org/init_build_environment.sh)'
      ```

  Note:
  - Do everything as an unprivileged user, not root, without sudo.
  - Using CPUs based on other architectures should be fine to compile ImmortalWrt, but more hacks are needed - No warranty at all.
  - You must __not__ have spaces or non-ascii characters in PATH or in the work folders on the drive.
  - If you're using Windows Subsystem for Linux (or WSL), removing Windows folders from PATH is required, please see [Build system setup WSL](https://openwrt.org/docs/guide-developer/build-system/wsl) documentation.
  - Using macOS as the host build OS is __not__ recommended. No warranty at all. You can get tips from [Build system setup macOS](https://openwrt.org/docs/guide-developer/build-system/buildroot.exigence.macosx) documentation.
  - For more details, please see [Build system setup](https://openwrt.org/docs/guide-developer/build-system/install-buildsystem) documentation.

  ### Quickstart
  1. Run `git clone -b <branch> --single-branch --filter=blob:none https://github.com/immortalwrt/immortalwrt` to clone the source code.
  2. Run `cd immortalwrt` to enter source directory.
  3. Run `./scripts/feeds update -a` to obtain all the latest package definitions defined in feeds.conf / feeds.conf.default
  4. Run `./scripts/feeds install -a` to install symlinks for all obtained packages into package/feeds/
  5. Run `make menuconfig` to select your preferred configuration for the toolchain, target system & firmware packages.
  6. Run `make` to build your firmware. This will download all sources, build the cross-compile toolchain and then cross-compile the GNU/Linux kernel & all chosen applications for your target system.

  ### Related Repositories
  The main repository uses multiple sub-repositories to manage packages of different categories. All packages are installed via the OpenWrt package manager called opkg. If you're looking to develop the web interface or port packages to ImmortalWrt, please find the fitting repository below.
  - [LuCI Web Interface](https://github.com/immortalwrt/luci): Modern and modular interface to control the device via a web browser.
  - [ImmortalWrt Packages](https://github.com/immortalwrt/packages): Community repository of ported packages.
  - [OpenWrt Routing](https://github.com/openwrt/routing): Packages specifically focused on (mesh) routing.
  - [OpenWrt Video](https://github.com/openwrt/video): Packages specifically focused on display servers and clients (Xorg and Wayland).

## Support Information
For a list of supported devices see the [OpenWrt Hardware Database](https://openwrt.org/supported_devices)
  ### Documentation
  - [Quick Start Guide](https://openwrt.org/docs/guide-quick-start/start)
  - [User Guide](https://openwrt.org/docs/guide-user/start)
  - [Developer Documentation](https://openwrt.org/docs/guide-developer/start)
  - [Technical Reference](https://openwrt.org/docs/techref/start)

  ### Support Community
  - Support Chat: group [@ctcgfw_openwrt_discuss](https://t.me/ctcgfw_openwrt_discuss) on [Telegram](https://telegram.org/).
  - Support Chat: group [#immortalwrt](https://matrix.to/#/#immortalwrt:matrix.org) on [Matrix](https://matrix.org/).

## License
ImmortalWrt is licensed under [GPL-2.0-only](https://spdx.org/licenses/GPL-2.0-only.html).

## Acknowledgements
<table>
  <tr>
    <td><a href="https://dlercloud.com/"><img src="https://user-images.githubusercontent.com/22235437/111103249-f9ec6e00-8588-11eb-9bfc-67cc55574555.png" width="183" height="52" border="0" alt="Dler Cloud"></a></td>
    <td><a href="https://www.jetbrains.com/"><img src="https://resources.jetbrains.com/storage/products/company/brand/logos/jb_square.png" width="120" height="120" border="0" alt="JetBrains Black Box Logo logo"></a></td>
    <td><a href="https://sourceforge.net/"><img src="https://sourceforge.net/sflogo.php?type=17&group_id=3663829" alt="SourceForge" width=200></a></td>
  </tr>
</table>
