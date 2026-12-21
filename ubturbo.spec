%global version    1.0.0
%global release_version 24
%global __strip /bin/true

# Kernel used to build the prebuilt (-kmod) modules. Prefer the running
# kernel; otherwise fall back to the newest installed kernel that actually
# has a kbuild tree (`ls -t /lib/modules | head -n 1` alone can pick a
# non-kernel directory such as an smap/ucache leftover).
%{!?kernel_version:%global kernel_version %(if [ -f /lib/modules/$(uname -r)/build/Makefile ]; then uname -r; else for d in $(ls -t /lib/modules 2>/dev/null); do if [ -f /lib/modules/$d/build/Makefile ]; then echo $d; break; fi; done; fi)}

%global build_subdir %{name}-%{version}

Name:          ubturbo
Version:       %{version}
Release:       %{release_version}
Summary:       ubturbo - hierarchical memory management framework
License:       MulanPSL2
URL:           https://gitee.com/openeuler/ubturbo.git
Source0:       %{name}-%{version}.tar.gz
Source1:       dkms_smap.conf
Source2:       dkms_ucache.conf
Source3:       dkms_ubdma.conf
Provides:      %{name}
BuildRoot:     %{buildroot}
ExclusiveArch: aarch64

# ─── Kernel module build (prebuilt .ko for the build-host kernel; other kernels are covered by the -dkms packages) ───
BuildRequires: kernel-devel
BuildRequires: make
BuildRequires: gcc
BuildRequires: flex bison elfutils-libelf-devel
BuildRequires: openssl openssl-devel ncurses-devel dwarves
BuildRequires: patch

# ─── Main framework + rmrs/ucache/smap user-space build ───
BuildRequires: cmake
BuildRequires: ninja-build
BuildRequires: libboundscheck
BuildRequires: rapidjson
BuildRequires: libvirt-devel

# ─── Build helpers ───
BuildRequires: chrpath

# ─── Base tools ───
BuildRequires: coreutils

# ─── Main package runtime dependencies (systemd macros auto-expand Requires(post/preun/postun)) ───
Requires:        coreutils
Requires:        libboundscheck
Requires:        libvirt-libs
Requires(post):  shadow-utils
%{?systemd_requires}

# ─── DKMS host dependencies (the -dkms packages ship source trees; modules are
# ─── built & installed by dkms on the target). kernel-devel ships a pre-generated
# ─── kbuild tree, so building out-of-tree modules does not need
# ─── flex/bison (pachy parser) / ncurses (menuconfig) / dwarves (pahole BTF).
# ─── kernel-devel stays unversioned on purpose: the kbuild tree is needed for
# ─── the *running* kernel, which cannot be expressed at package build time.
# ─── %post therefore only registers the source with dkms when the matching
# ─── kernel-devel is missing (see the %post <mod>-dkms sections).
%define dkms_reqs() %{expand:\
Requires:       dkms \
Requires:       gcc \
Requires:       make \
Requires:       kernel-devel \
}

%description
ubturbo is based on the hardware-enhanced hot and cold identification
capabilities, providing hierarchical memory management, including memory
migration, hot and cold data flow, etc, and accelerating application
performance.

This package contains the ubturbo framework core: the main executable
(ub_turbo_exec), the client SDK runtime library (libubturbo_client.so),
framework configuration, and the systemd service unit.

# ─── Path macros ───
%define smap_libsmap_dir  %{_libdir}
%define udev_rules_dir    %{_sysconfdir}/udev/rules.d
%define systemd_unit_dir  /usr/lib/systemd/system
%define ubturbo_dir       /opt/ubturbo
%define ubturbo_bin_dir   /opt/ubturbo/bin
%define ubturbo_conf_dir  /opt/ubturbo/conf
%define smap_conf_dir     /opt/ubturbo/conf/smap
%define smap_conf_file    %{smap_conf_dir}/smap_strategy.conf
%define ubturbo_log_dir   /var/log/ubturbo
%define ubturbo_include_dir /usr/include/ubturbo
# Prebuilt modules install location (build-host kernel)
%define kmod_extra_dir  /lib/modules/%{kernel_version}/extra
# DKMS kernel module source trees (installed on the target and managed by dkms)
%define dkms_smap_src_dir   /usr/src/ubturbo-smap-%{version}
%define dkms_ucache_src_dir /usr/src/ubturbo-ucache-%{version}
%define dkms_ubdma_src_dir  /usr/src/ubturbo-ubdma-%{version}

%define debug_package %{nil}

# =============================================================================
# Subpackages
#
# Kernel modules ship as a package pair per module family:
#   - <name>-dkms : source package, ships the DKMS source tree under
#                   /usr/src/<name>-<version>/ + dkms.conf; at install time
#                   dkms builds it against the running kernel and places
#                   .ko under /lib/modules/<kver>/updates/
#   - <name>-kmod : prebuilt .ko for the kernel-devel available on the
#                   build host, under /lib/modules/<kver>/extra/
# The two can co-exist (they do not overlap: one installs to
# /lib/modules/<kver>/extra/, the other to /lib/modules/<kver>/updates/).
# =============================================================================

%package ubdma-kmod
Summary: ubturbo UB-DMA prebuilt kernel module (ub_dma.ko)
Requires:       ubturbo = %{version}-%{release}
Requires(post): kmod
Requires(postun): kmod

%description ubdma-kmod
This package contains the UB-DMA kernel module (ub_dma.ko) prebuilt for the
kernel of the build host.

%package ubdma-dkms
Summary: ubturbo UB-DMA kernel module driver (DKMS source package)
Requires:       ubturbo = %{version}-%{release}
Requires(post): kmod
Requires(postun): kmod
%{dkms_reqs}

%description ubdma-dkms
This package contains the UB-DMA kernel module source tree and DKMS
configuration (module ub_dma). At install time dkms builds and installs it
for the running kernel; after a kernel upgrade dkms autoinstall rebuilds it.

%package smap
Summary: ubturbo SMAP user-space library and strategy configuration
Requires:       ubturbo = %{version}-%{release}

%description smap
This package contains the SMAP user-space library (libsmap.so) and the SMAP
strategy configuration. The device permission udev rule (99-smap.rules) is
shipped in the main ubturbo package.

%package smap-kmod
Summary: ubturbo SMAP prebuilt kernel module
Requires:       ubturbo = %{version}-%{release}
Requires(post): kmod
Requires(postun): kmod

%description smap-kmod
This package contains the SMAP kernel module (smap.ko, unified kernel
module that embeds tracking/scan and tiering/migration) prebuilt for the
kernel of the build host.

%package smap-dkms
Summary: ubturbo SMAP kernel module (DKMS source package)
Requires:       ubturbo = %{version}-%{release}
Requires(post): kmod
Requires(postun): kmod
%{dkms_reqs}

%description smap-dkms
This package contains the SMAP kernel module source tree and DKMS
configuration (module smap, the unified kernel module). At install time
dkms builds and installs it for the running kernel; after a kernel upgrade
dkms autoinstall rebuilds it.

%package rmrs
Summary: ubturbo rmrs plugin and auxiliary scripts
Requires: ubturbo = %{version}-%{release}

%description rmrs
This package contains the rmrs plugin (librmrs_ubturbo_plugin.so) and its
configuration files.

%package ucache
Summary: ubturbo UCache user-space plugin
Requires:       ubturbo      = %{version}-%{release}
Requires:       ubturbo-rmrs = %{version}-%{release}
Requires:       ubturbo-smap = %{version}-%{release}

%description ucache
This package contains the ucache user-space plugin library
(libucache_os_turbo_plugin.so) plus its configuration.

%package ucache-kmod
Summary: ubturbo UCache prebuilt kernel module (ucache.ko)
Requires:       ubturbo = %{version}-%{release}
Requires(post): kmod
Requires(postun): kmod

%description ucache-kmod
This package contains the Huawei UCache kernel module (ucache.ko) prebuilt
for the kernel of the build host.

%package ucache-dkms
Summary: ubturbo UCache kernel module (DKMS source package)
Requires:       ubturbo = %{version}-%{release}
Requires(post): kmod
Requires(postun): kmod
%{dkms_reqs}

%description ucache-dkms
This package contains the Huawei UCache kernel module source tree and DKMS
configuration (module ucache). At install time dkms builds and installs it
for the running kernel; after a kernel upgrade dkms autoinstall rebuilds it.

%package devel
Summary: ubturbo development headers
Requires: ubturbo = %{version}-%{release}

%description devel
This package contains the ubturbo development headers: the client SDK
headers for building external consumers of libubturbo_client.so, and the
daemon-internal headers (config / IPC server / logger) for building
in-process plugins loaded by ub_turbo_exec. Plugin-specific client
interface data contracts ship in the per-plugin devel subpackages
(ubturbo-smap-devel / ubturbo-rmrs-devel / ubturbo-ucache-devel).

%package smap-devel
Summary: ubturbo SMAP client interface development headers
Requires: ubturbo-devel = %{version}-%{release}

%description smap-devel
This package contains the SMAP client interface data contract header
(smap_interface.h) for building external consumers of the SMAP client
API exposed by libubturbo_client.so.

%package rmrs-devel
Summary: ubturbo rmrs client interface development headers
Requires: ubturbo-devel = %{version}-%{release}

%description rmrs-devel
This package contains the rmrs client interface data contract header
(turbo_rmrs_interface.h) for building external consumers of the rmrs
client API exposed by libubturbo_client.so.

%package ucache-devel
Summary: ubturbo ucache client interface development headers
Requires: ubturbo-devel = %{version}-%{release}

%description ucache-devel
This package contains the ucache client interface data contract header
(turbo_ucache_interface.h) for building external consumers of the ucache
client API exposed by libubturbo_client.so.

# Prebuilt vs DKMS packages are mutually exclusive (both install modules
# for the same module family)
# =============================================================================
# Prep & Build
# =============================================================================

# KERNEL_VERSION variant passed to the prebuilt smap module build and baked
# into the smap-dkms package's dkms.conf (ocos/velinux/openEuler; controls
# KERNEL_*/HAM macros in the drivers/tiering Makefiles). No auto-detection:
# default openEuler, ocos/velinux must be passed explicitly:
#   rpmbuild --define 'kernel_variant ocos' ...
%{!?kernel_variant:%global kernel_variant openEuler}

%prep
%setup -q -T -b 0 -n %{build_subdir}

%build
kver="%{kernel_version}"
kbuild=/lib/modules/$kver/build
if [ ! -f "$kbuild/Makefile" ]; then
    echo "ERROR: kernel-devel for $kver not found ($kbuild/Makefile missing)" >&2
    echo "Please install: dnf install kernel-devel" >&2
    exit 1
fi

# Build ubdma kernel module
cd %{_builddir}/%{build_subdir}/plugins/ubdma/src && \
    make -j$(nproc) -C "$kbuild" M=$PWD modules

# Build smap kernel module (KERNEL_VERSION=%{kernel_variant})
# The SMAP kernel modules are unified into a single smap.ko, built from
# src/kernel (no drivers/tiering split, no Module.symvers hand-off)
cd %{_builddir}/%{build_subdir}/plugins/smap/src/kernel && \
    make -j$(nproc) -C "$kbuild" M=$PWD KERNEL_VERSION=%{kernel_variant} modules

# Build smap user-space library (kernel module wheels are built above)
cd %{_builddir}/%{build_subdir}/plugins/smap && \
    cmake -DCMAKE_BUILD_TYPE=Release . && \
    make -j$(nproc) install

# Build rmrs (ubturbo framework)
# --no-package: `all` triggers RPM packaging in build.sh, the inner build
# inside rpmbuild must only run the CMake build
cd %{_builddir}/%{build_subdir} && bash -x build.sh -c --no-package

# Build ucache user-space plugin
cd %{_builddir}/%{build_subdir}/plugins/ucache && bash -x build.sh -c

# Build ucache kernel module
cd %{_builddir}/%{build_subdir}/plugins/smap/src/ucache && \
    make -j$(nproc) -C "$kbuild" M=$PWD modules

%install
rm -rf ${RPM_BUILD_ROOT}

# ─── Main package: ubturbo framework ───
mkdir -p -m 0750 ${RPM_BUILD_ROOT}%{ubturbo_dir}
mkdir -p -m 0700 ${RPM_BUILD_ROOT}%{ubturbo_bin_dir}
mkdir -p -m 0700 ${RPM_BUILD_ROOT}%{ubturbo_conf_dir}
mkdir -p -m 0755 ${RPM_BUILD_ROOT}%{smap_libsmap_dir}
mkdir -p -m 0755 ${RPM_BUILD_ROOT}%{systemd_unit_dir}
mkdir -p -m 0700 ${RPM_BUILD_ROOT}%{ubturbo_log_dir}

# ub_turbo_exec: 0500 ubturbo:ubturbo
install -m 0500 %{_builddir}/%{build_subdir}/dist/release/bin/ub_turbo_exec \
    ${RPM_BUILD_ROOT}%{ubturbo_bin_dir}/
# /usr/lib64/libubturbo_client.so: 0550 ubturbo:ubturbo (r-xr-x---)
# Install real file with version, then create symlinks:
#   libubturbo_client.so -> libubturbo_client.so.1 -> libubturbo_client.so.1.0.0
install -m 0550 %{_builddir}/%{build_subdir}/dist/release/lib/libubturbo_client.so \
    ${RPM_BUILD_ROOT}%{smap_libsmap_dir}/libubturbo_client.so.%{version}
ln -s libubturbo_client.so.%{version} \
    ${RPM_BUILD_ROOT}%{smap_libsmap_dir}/libubturbo_client.so.1
ln -s libubturbo_client.so.1 \
    ${RPM_BUILD_ROOT}%{smap_libsmap_dir}/libubturbo_client.so
# ubturbo.conf: 0600 ubturbo:ubturbo (rw-------)
install -m 0600 %{_builddir}/%{build_subdir}/dist/release/conf/ubturbo.conf \
    ${RPM_BUILD_ROOT}%{ubturbo_conf_dir}/
# ubturbo_plugin_admission.conf: 0600 ubturbo:ubturbo
install -m 0600 %{_builddir}/%{build_subdir}/dist/release/conf/ubturbo_plugin_admission.conf \
    ${RPM_BUILD_ROOT}%{ubturbo_conf_dir}/
# ubturbo.service: 0644 root:root
install -m 0644 %{_builddir}/%{build_subdir}/build/rpm/ubturbo.service \
    ${RPM_BUILD_ROOT}%{systemd_unit_dir}/
# 99-smap.rules: 0644 root:root (read by udevd as root, world-readable is the
# udev convention), ships in the main package so every module delivery
# (-kmod/-dkms, all of which require ubturbo) has the rule on disk before
# the module can be loaded and its device nodes created at uevent time
mkdir -p -m 0755 ${RPM_BUILD_ROOT}%{udev_rules_dir}
install -m 0644 %{_builddir}/%{build_subdir}/plugins/smap/99-smap.rules \
    ${RPM_BUILD_ROOT}%{udev_rules_dir}/

# ─── rmrs subpackage ───
# Install real file with version, then create symlinks:
#   librmrs_ubturbo_plugin.so -> librmrs_ubturbo_plugin.so.1 -> librmrs_ubturbo_plugin.so.1.0.0
install -m 0500 %{_builddir}/%{build_subdir}/dist/release/lib/librmrs_ubturbo_plugin.so \
    ${RPM_BUILD_ROOT}%{_libdir}/librmrs_ubturbo_plugin.so.%{version}
ln -s librmrs_ubturbo_plugin.so.%{version} \
    ${RPM_BUILD_ROOT}%{_libdir}/librmrs_ubturbo_plugin.so.1
ln -s librmrs_ubturbo_plugin.so.1 \
    ${RPM_BUILD_ROOT}%{_libdir}/librmrs_ubturbo_plugin.so
install -m 0600 %{_builddir}/%{build_subdir}/dist/release/conf/plugin_rmrs.conf \
    ${RPM_BUILD_ROOT}%{ubturbo_conf_dir}/

# ─── smap user-space subpackage ───
install -m 0500 %{_builddir}/%{build_subdir}/plugins/smap/output/smap/lib/libsmap.so \
    ${RPM_BUILD_ROOT}%{smap_libsmap_dir}/libsmap.so.%{version}
ln -s libsmap.so.%{version} \
    ${RPM_BUILD_ROOT}%{smap_libsmap_dir}/libsmap.so.1
ln -s libsmap.so.1 \
    ${RPM_BUILD_ROOT}%{smap_libsmap_dir}/libsmap.so
# smap_strategy.conf: 0640 ubturbo:ubturbo. Plain %config — the config
# semantics change between releases (keys removed/renamed, defaults adjusted),
# so upgrades must land the shipped file at the path; local user modifications
# are saved as .rpmsave. The parser's built-in defaults cover keys absent from
# either file, as fallback for cold reads.
mkdir -p -m 0755 ${RPM_BUILD_ROOT}%{smap_conf_dir}
install -m 0640 %{_builddir}/%{build_subdir}/plugins/smap/conf/smap_strategy.conf \
    ${RPM_BUILD_ROOT}%{smap_conf_file}

# ─── smap-kmod subpackage: prebuilt .ko into modules extra dir ───
mkdir -p -m 0755 ${RPM_BUILD_ROOT}%{kmod_extra_dir}
install -m 0500 %{_builddir}/%{build_subdir}/plugins/smap/src/kernel/smap.ko \
    ${RPM_BUILD_ROOT}%{kmod_extra_dir}/

# ─── smap-dkms subpackage: source tree + dkms.conf ───
mkdir -p -m 0755 ${RPM_BUILD_ROOT}%{dkms_smap_src_dir}/src
cp -a %{_builddir}/%{build_subdir}/plugins/smap/src/kernel ${RPM_BUILD_ROOT}%{dkms_smap_src_dir}/src/
# common.h sits one level above src/kernel (kernel_common.h includes
# "common.h"; the Makefile relies on -I$(src)/.. in the dkms tree too)
install -m 0644 %{_builddir}/%{build_subdir}/plugins/smap/src/common.h \
    ${RPM_BUILD_ROOT}%{dkms_smap_src_dir}/src/
%{__install} -m 0644 %{SOURCE1} ${RPM_BUILD_ROOT}%{dkms_smap_src_dir}/dkms.conf
# Bake the KERNEL_VERSION variant into the embedded build rules
sed -i "s|@KERNEL_VARIANT@|%{kernel_variant}|g" \
    ${RPM_BUILD_ROOT}%{dkms_smap_src_dir}/dkms.conf

# ─── ubdma-kmod subpackage ───
install -m 0500 %{_builddir}/%{build_subdir}/plugins/ubdma/src/ub_dma.ko \
    ${RPM_BUILD_ROOT}%{kmod_extra_dir}/

# ─── ubdma-dkms subpackage: source tree + dkms.conf ───
mkdir -p -m 0755 ${RPM_BUILD_ROOT}%{dkms_ubdma_src_dir}
cp -a %{_builddir}/%{build_subdir}/plugins/ubdma/src/. ${RPM_BUILD_ROOT}%{dkms_ubdma_src_dir}/
%{__install} -m 0644 %{SOURCE3} ${RPM_BUILD_ROOT}%{dkms_ubdma_src_dir}/dkms.conf

# ─── ucache-dkms subpackage: source tree + dkms.conf ───
mkdir -p -m 0755 ${RPM_BUILD_ROOT}%{dkms_ucache_src_dir}/src
cp -a %{_builddir}/%{build_subdir}/plugins/smap/src/ucache ${RPM_BUILD_ROOT}%{dkms_ucache_src_dir}/src/
%{__install} -m 0644 %{SOURCE2} ${RPM_BUILD_ROOT}%{dkms_ucache_src_dir}/dkms.conf

# ─── ucache-kmod subpackage ───
install -m 0500 %{_builddir}/%{build_subdir}/plugins/smap/src/ucache/ucache.ko \
    ${RPM_BUILD_ROOT}%{kmod_extra_dir}/

# dkms safety: the source trees must not contain build artifacts
for d in %{dkms_smap_src_dir} %{dkms_ucache_src_dir} %{dkms_ubdma_src_dir}; do
    find ${RPM_BUILD_ROOT}$d \
        \( -name '*.o' -o -name '*.ko' -o -name '*.mod' -o -name '*.mod.c' \
        -o -name 'Module.symvers' -o -name '.*.cmd' -o -name '.*.d' \
        -o -name 'Module.markers' -o -name 'modules.order' \) -delete 2>/dev/null || true
done
# Inject the real version into each tree's dkms.conf
for m in ubturbo-smap ubturbo-ucache ubturbo-ubdma; do
    sed -i "s/^PACKAGE_VERSION=.*/PACKAGE_VERSION=\"%{version}\"/" \
        ${RPM_BUILD_ROOT}/usr/src/${m}-%{version}/dkms.conf
done

# ─── ucache user-space subpackage ───
install -m 0500 %{_builddir}/%{build_subdir}/plugins/ucache/cmake-build-release/lib/libucache_os_turbo_plugin.so \
    ${RPM_BUILD_ROOT}%{_libdir}/libucache_os_turbo_plugin.so.%{version}
ln -s libucache_os_turbo_plugin.so.%{version} \
    ${RPM_BUILD_ROOT}%{_libdir}/libucache_os_turbo_plugin.so.1
ln -s libucache_os_turbo_plugin.so.1 \
    ${RPM_BUILD_ROOT}%{_libdir}/libucache_os_turbo_plugin.so
install -m 0600 %{_builddir}/%{build_subdir}/plugins/ucache/cmake-build-release/conf/plugin_turbo_ucache.conf \
    ${RPM_BUILD_ROOT}%{ubturbo_conf_dir}/

# ─── devel subpackages ───
# Client SDK headers: their symbols live in libubturbo_client.so (or are
# pure data contracts). turbo_serialize.h is kept as the header-only IPC
# payload (de)serialization contract.
# Daemon-internal headers (turbo_conf.h / turbo_ipc_server.h /
# turbo_logger.h) are shipped for in-process plugin development: their
# symbols are exported only by ub_turbo_exec (-Wl,-E) and resolved at
# dlopen time, so plugins must be built against the same daemon version.
# Core SDK headers -> ubturbo-devel (owns the include dir); per-plugin
# interface contracts -> ubturbo-<plugin>-devel. ubdma has no public
# client header, hence no ubdma-devel subpackage.
mkdir -p -m 0755 ${RPM_BUILD_ROOT}%{ubturbo_include_dir}
install -m 0644 %{_builddir}/%{build_subdir}/include/turbo_conf.h \
    ${RPM_BUILD_ROOT}%{ubturbo_include_dir}/
install -m 0644 %{_builddir}/%{build_subdir}/include/turbo_def.h \
    ${RPM_BUILD_ROOT}%{ubturbo_include_dir}/
install -m 0644 %{_builddir}/%{build_subdir}/include/turbo_ipc_client.h \
    ${RPM_BUILD_ROOT}%{ubturbo_include_dir}/
install -m 0644 %{_builddir}/%{build_subdir}/include/turbo_ipc_server.h \
    ${RPM_BUILD_ROOT}%{ubturbo_include_dir}/
install -m 0644 %{_builddir}/%{build_subdir}/include/turbo_logger.h \
    ${RPM_BUILD_ROOT}%{ubturbo_include_dir}/
install -m 0644 %{_builddir}/%{build_subdir}/src/sdk/include/turbo_serialize.h \
    ${RPM_BUILD_ROOT}%{ubturbo_include_dir}/
# smap-devel
install -m 0644 %{_builddir}/%{build_subdir}/src/smap/smap_interface.h \
    ${RPM_BUILD_ROOT}%{ubturbo_include_dir}/
# rmrs-devel
install -m 0644 %{_builddir}/%{build_subdir}/src/sdk/turbo_rmrs_interface.h \
    ${RPM_BUILD_ROOT}%{ubturbo_include_dir}/
# ucache-devel
install -m 0644 %{_builddir}/%{build_subdir}/src/sdk/turbo_ucache_interface.h \
    ${RPM_BUILD_ROOT}%{ubturbo_include_dir}/

%clean
rm -rf ${RPM_BUILD_ROOT}

%files
%attr(0750,ubturbo,ubturbo) %dir %{ubturbo_dir}
%attr(0500,ubturbo,ubturbo) %dir %{ubturbo_bin_dir}
%attr(0700,ubturbo,ubturbo) %dir %{ubturbo_conf_dir}
%attr(0700,ubturbo,ubturbo) %dir %{ubturbo_log_dir}
%attr(0500,ubturbo,ubturbo) %{ubturbo_bin_dir}/ub_turbo_exec
%attr(0600,ubturbo,ubturbo) %{ubturbo_conf_dir}/ubturbo.conf
%attr(0600,ubturbo,ubturbo) %{ubturbo_conf_dir}/ubturbo_plugin_admission.conf
%attr(0550,ubturbo,ubturbo) %{smap_libsmap_dir}/libubturbo_client.so.%{version}
%{smap_libsmap_dir}/libubturbo_client.so.1
%{smap_libsmap_dir}/libubturbo_client.so
%attr(0644,root,root)      %{systemd_unit_dir}/ubturbo.service
%attr(0644,root,root)      %{udev_rules_dir}/99-smap.rules

%files ubdma-kmod
%defattr(-,ubturbo,ubturbo)
%attr(0500,ubturbo,ubturbo) %{kmod_extra_dir}/ub_dma.ko

%files ubdma-dkms
%defattr(-,ubturbo,ubturbo)
%{dkms_ubdma_src_dir}/

%files smap
%attr(0500,ubturbo,ubturbo) %{smap_libsmap_dir}/libsmap.so.%{version}
%{smap_libsmap_dir}/libsmap.so.1
%{smap_libsmap_dir}/libsmap.so
%dir %attr(0755,ubturbo,ubturbo) %{smap_conf_dir}
%config %attr(0640,ubturbo,ubturbo) %{smap_conf_file}

%files smap-kmod
%defattr(-,ubturbo,ubturbo)
%attr(0500,ubturbo,ubturbo) %{kmod_extra_dir}/smap.ko

%files smap-dkms
%defattr(-,ubturbo,ubturbo)
%{dkms_smap_src_dir}/

%files rmrs
%attr(0500,ubturbo,ubturbo) %{_libdir}/librmrs_ubturbo_plugin.so.%{version}
%{_libdir}/librmrs_ubturbo_plugin.so.1
%{_libdir}/librmrs_ubturbo_plugin.so
%attr(0600,ubturbo,ubturbo) %{ubturbo_conf_dir}/plugin_rmrs.conf

%files ucache
%defattr(-,root,root)
%attr(0500,ubturbo,ubturbo) %{_libdir}/libucache_os_turbo_plugin.so.%{version}
%{_libdir}/libucache_os_turbo_plugin.so.1
%{_libdir}/libucache_os_turbo_plugin.so
%config %attr(0600,ubturbo,ubturbo) %{ubturbo_conf_dir}/plugin_turbo_ucache.conf

%files ucache-kmod
%defattr(-,ubturbo,ubturbo)
%attr(0500,ubturbo,ubturbo) %{kmod_extra_dir}/ucache.ko

%files ucache-dkms
%defattr(-,ubturbo,ubturbo)
%{dkms_ucache_src_dir}/

%files devel
%attr(0755,root,root) %dir %{ubturbo_include_dir}
%attr(0644,root,root) %{ubturbo_include_dir}/turbo_conf.h
%attr(0644,root,root) %{ubturbo_include_dir}/turbo_def.h
%attr(0644,root,root) %{ubturbo_include_dir}/turbo_ipc_client.h
%attr(0644,root,root) %{ubturbo_include_dir}/turbo_ipc_server.h
%attr(0644,root,root) %{ubturbo_include_dir}/turbo_logger.h
%attr(0644,root,root) %{ubturbo_include_dir}/turbo_serialize.h

%files smap-devel
%attr(0644,root,root) %{ubturbo_include_dir}/smap_interface.h

%files rmrs-devel
%attr(0644,root,root) %{ubturbo_include_dir}/turbo_rmrs_interface.h

%files ucache-devel
%attr(0644,root,root) %{ubturbo_include_dir}/turbo_ucache_interface.h

# ─── Main package ubturbo ───
%pre
if command -v groupadd >/dev/null 2>&1; then
    getent group ubturbo >/dev/null || groupadd -r ubturbo
    getent passwd ubturbo >/dev/null || \
        useradd -r -g ubturbo -s /sbin/nologin -d %{ubturbo_dir} ubturbo
fi

%post
%systemd_post ubturbo.service

%preun
%systemd_preun ubturbo.service

%postun
%systemd_postun_with_restart ubturbo.service

# ─── rmrs subpackage ───
%post rmrs
if [ "$1" -ge 1 ]; then
    %systemd_postun_with_restart ubturbo.service
fi

%postun rmrs
if [ "$1" -ge 1 ]; then
    %systemd_postun_with_restart ubturbo.service
fi

# ─── ubdma-kmod subpackage (prebuilt) ───
%post ubdma-kmod
depmod -a || :

%preun ubdma-kmod
if [ "$1" = 0 ]; then
    if command -v modprobe >/dev/null 2>&1; then
        modprobe -r ub_dma || :
    fi
fi

%postun ubdma-kmod
depmod -a || :

# ─── ubdma-dkms subpackage (DKMS) ───
%post ubdma-dkms
if command -v dkms >/dev/null 2>&1; then
    dkms add -m ubturbo-ubdma -v %{version} 2>/dev/null || true
    kver=$(uname -r)
    if [ ! -f "/lib/modules/$kver/build/Makefile" ]; then
        echo "WARNING: kernel-devel for the running kernel ($kver) is not installed;" >&2
        echo "         ubturbo-ubdma is registered with dkms only, the module will be" >&2
        echo "         built after: dnf install kernel-devel-$kver" >&2
        exit 0
    fi
    # Build and install for the running kernel right away; a real build
    # failure fails the whole install (dnf rollback)
    dkms install -m ubturbo-ubdma -v %{version}
fi

%preun ubdma-dkms
if [ "$1" = 0 ]; then
    if command -v modprobe >/dev/null 2>&1; then
        modprobe -r ub_dma || :
    fi
    dkms remove -m ubturbo-ubdma -v %{version} --all || true
fi

%postun ubdma-dkms
# %preun already removed the /usr/src tree and each kernel's modules via dkms
# remove; fallback for leftovers (only on final erase, $1 = 0): on upgrade
# ($1 >= 1) the /usr/src tree belongs to the newly installed version.
if [ "$1" = 0 ]; then
    rm -rf /usr/src/ubturbo-ubdma-%{version}
fi
depmod -a || :

# ─── smap user-space subpackage ───

# ─── smap-kmod subpackage (prebuilt) ───
%post smap-kmod
depmod -a || :

%preun smap-kmod
if [ "$1" = 0 ]; then
    if command -v modprobe >/dev/null 2>&1; then
        modprobe -r smap || :
    fi
fi

%postun smap-kmod
depmod -a || :

# ─── smap-dkms subpackage (DKMS) ───
%post smap-dkms
if command -v dkms >/dev/null 2>&1; then
    dkms add -m ubturbo-smap -v %{version} 2>/dev/null || true
    kver=$(uname -r)
    if [ ! -f "/lib/modules/$kver/build/Makefile" ]; then
        echo "WARNING: kernel-devel for the running kernel ($kver) is not installed;" >&2
        echo "         ubturbo-smap is registered with dkms only, the module will be" >&2
        echo "         built after: dnf install kernel-devel-$kver" >&2
        exit 0
    fi
    # Build and install for the running kernel right away; a real build
    # failure fails the whole install (dnf rollback)
    dkms install -m ubturbo-smap -v %{version}
fi

%preun smap-dkms
if [ "$1" = 0 ]; then
    if command -v modprobe >/dev/null 2>&1; then
        modprobe -r smap || :
    fi
    dkms remove -m ubturbo-smap -v %{version} --all || true
fi

%postun smap-dkms
# %preun already removed the /usr/src tree and each kernel's modules via dkms
# remove; fallback for leftovers (only on final erase, $1 = 0): on upgrade
# ($1 >= 1) the /usr/src tree belongs to the newly installed version.
if [ "$1" = 0 ]; then
    rm -rf /usr/src/ubturbo-smap-%{version}
fi
depmod -a || :

# ─── ucache-kmod subpackage (prebuilt) ───
%post ucache-kmod
depmod -a || :

%preun ucache-kmod
if [ "$1" = 0 ]; then
    if command -v modprobe >/dev/null 2>&1; then
        modprobe -r ucache || :
    fi
fi

%postun ucache-kmod
depmod -a || :

# ─── ucache-dkms subpackage (DKMS) ───
%post ucache-dkms
if command -v dkms >/dev/null 2>&1; then
    dkms add -m ubturbo-ucache -v %{version} 2>/dev/null || true
    kver=$(uname -r)
    if [ ! -f "/lib/modules/$kver/build/Makefile" ]; then
        echo "WARNING: kernel-devel for the running kernel ($kver) is not installed;" >&2
        echo "         ubturbo-ucache is registered with dkms only, the module will be" >&2
        echo "         built after: dnf install kernel-devel-$kver" >&2
        exit 0
    fi
    # Build and install for the running kernel right away; a real build
    # failure fails the whole install (dnf rollback)
    dkms install -m ubturbo-ucache -v %{version}
fi

%preun ucache-dkms
if [ "$1" = 0 ]; then
    if command -v modprobe >/dev/null 2>&1; then
        modprobe -r ucache || :
    fi
    dkms remove -m ubturbo-ucache -v %{version} --all || true
fi

%postun ucache-dkms
# %preun already removed the /usr/src tree and each kernel's modules via dkms
# remove; fallback for leftovers (only on final erase, $1 = 0): on upgrade
# ($1 >= 1) the /usr/src tree belongs to the newly installed version.
if [ "$1" = 0 ]; then
    rm -rf /usr/src/ubturbo-ucache-%{version}
fi
depmod -a || :
