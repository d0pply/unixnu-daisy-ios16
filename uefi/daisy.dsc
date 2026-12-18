##
#  Xiaomi Mi A2 Lite (daisy, MSM8953) Platform DSC for Mu-Silicium UEFI.
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

[Defines]
  PLATFORM_NAME                  = daisy
  PLATFORM_GUID                  = 7F9B2C10-4D3A-4E81-9B12-DA1570008953
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x00010005
  OUTPUT_DIRECTORY               = Build/daisyPkg
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = RELEASE|DEBUG
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = daisyPkg/daisy.fdf

  # 0 = SimpleFbDxe publishes GOP over lk2nd's initialized framebuffer at 0x90001000.
  USE_CUSTOM_DISPLAY_DRIVER      = 0

!include Msm8953Pkg/Msm8953Pkg.dsc.inc

[PcdsFixedAtBuild]
  # DDR Memory base for UEFI (upper 2 GiB bank 0x80000000..0xFFFFFFFF;
  # lower 1 GiB bank 0x40000000..0x7FFFFFFF is added from FDT by DaisyBootMemoryDxe)
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x80000000

  # UEFI Stack (above UEFI FD at 0x9C000000..0x9C300000)
  gArmPlatformTokenSpaceGuid.PcdCPUCoresStackBase|0x9C390000
  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x40000

  # SMBIOS
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemManufacturer|"Xiaomi"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemModel|"Mi A2 Lite"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailModel|"daisy"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailSku|"Mi_A2_Lite_daisy"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemBoardModel|"Mi A2 Lite"

  # Simple Frame Buffer (verified from live daisy DTB: 1080x2280, r8g8b8 = 24bpp)
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferWidth|1080
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferHeight|2280
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferColorDepth|24

  # Platform PEI (vendor-free, no XBL HOB scan)
  gQcomPkgTokenSpaceGuid.PcdPlatformType|"LA"
  gQcomPkgTokenSpaceGuid.PcdBuildXblHobs|FALSE

[LibraryClasses]
  MemoryMapLib|daisyPkg/Library/MemoryMapLib/MemoryMapLib.inf
  ConfigurationMapLib|daisyPkg/Library/ConfigurationMapLib/ConfigurationMapLib.inf

  UniXNULib|UniXNUPkg/Library/UniXNULib/UniXNULib.inf
  FdtLib|MdePkg/Library/BaseFdtLib/BaseFdtLib.inf

[Components]
  daisyPkg/Drivers/DaisyBootMemoryDxe/DaisyBootMemoryDxe.inf

  UniXNUPkg/Application/UniXNU/UniXNU.inf
  UniXNUPkg/Driver/UniXNUDxe/UniXNUDxe.inf
  UniXNUPkg/Driver/UniXNURamDiskDxe/UniXNURamDiskDxe.inf
  DarwinBootPkg/Driver/DarwinBoot.inf
