# SPDX-License-Identifier: BSD-3-Clause
#
# Builds the module against a nixpkgs kernel, boots that kernel in a NixOS test VM and runs
# layout_lease_test on a fresh XFS:
#
#   nix-build vm.nix                                     # the default kernel of nixpkgs
#   nix-build vm.nix --argstr kernel linuxPackages_6_6   # or another one
#   nix-build vm.nix --arg blockOps true                 # with the kernel built again
#
# nixpkgs builds its kernels without CONFIG_EXPORTFS_BLOCK_OPS, and XFS then breaks a layout lease
# on a reflink only. So the module is loaded with force=1 and the test expects a reflink alone to
# break the lease. With blockOps the kernel is built again with the option, which keeps every core
# busy for an hour or more.
{
  pkgs ? import <nixpkgs> { },
  kernel ? "linuxPackages",
  blockOps ? false,
}:
let
  module =
    {
      stdenv,
      kernel,
      kernelModuleMakeFlags,
    }:
    stdenv.mkDerivation {
      pname = "layout_lease";
      version = kernel.version;
      src = ../module;
      nativeBuildInputs = kernel.moduleBuildDependencies;
      # Through the kernel's own modules_install, which nixpkgs has sign the module
      makeFlags = kernelModuleMakeFlags ++ [
        "-C"
        "${kernel.dev}/lib/modules/${kernel.modDirVersion}/build"
        "M=$(PWD)"
        "INSTALL_MOD_PATH=$(out)"
      ];
      buildFlags = [ "modules" ];
      installTargets = [ "modules_install" ];
    };

  test = pkgs.stdenv.mkDerivation {
    name = "layout_lease_test";
    src = ./..;
    buildPhase = ''
      $CC -O2 -Wall -Wextra -Werror -Imodule -o layout_lease_test test/layout_lease_test.c
    '';
    installPhase = ''
      install -D layout_lease_test $out/bin/layout_lease_test
    '';
  };

  # mkfs.xfs turns on features by default that an older kernel does not mount
  mkfsConf = "${pkgs.xfsprogs.out}/share/xfsprogs/mkfs/lts_${pkgs.lib.versions.majorMinor pkgs.${kernel}.kernel.version}.conf";
  suffix = pkgs.lib.optionalString blockOps "-block-ops";
  force = pkgs.lib.optionalString (!blockOps) "force=1";
  mode = pkgs.lib.optionalString (!blockOps) "reflink-only";
in
pkgs.testers.runNixOSTest {
  name = "layout-lease-${pkgs.${kernel}.kernel.version}${suffix}";

  nodes.machine =
    { config, lib, ... }:
    {
      boot.kernelPackages = pkgs.${kernel};
      boot.kernelPatches = lib.optional blockOps {
        name = "exportfs-block-ops";
        patch = null;
        structuredExtraConfig.EXPORTFS_BLOCK_OPS = lib.kernel.yes;
      };
      boot.extraModulePackages = [ (config.boot.kernelPackages.callPackage module { }) ];
      boot.kernelModules = [ "xfs" ];
      virtualisation.emptyDiskImages = [ 1024 ];
      environment.systemPackages = [
        pkgs.xfsprogs
        test
      ];
    };

  testScript = ''
    machine.succeed("modprobe layout_lease ${force}")
    machine.succeed("mkfs.xfs -q $(test -e ${mkfsConf} && echo -c options=${mkfsConf}) /dev/vdb")
    machine.succeed("mkdir -p /mnt/xfs && mount /dev/vdb /mnt/xfs")
    # So that the timeout case runs, and takes two seconds
    machine.succeed("echo 2 > /proc/sys/fs/lease-break-time")

    print(machine.succeed("layout_lease_test /mnt/xfs ${mode} 2>&1"))

    # An open device keeps the module, and with it the callbacks of its leases, loaded
    machine.succeed("bash -c 'exec 9<>/dev/layout_lease; ! rmmod layout_lease'")
    machine.succeed("rmmod layout_lease")
    machine.fail(
        "dmesg | grep -E 'BUG:|Oops:|WARNING: CPU|locks_delete_lock|layout_lease: release failed'"
    )
  '';
}
