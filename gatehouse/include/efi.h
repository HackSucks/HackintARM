// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * gatehouse/include/efi.h
 *
 * Minimal, self-contained UEFI definitions. No EDK2 / gnu-efi dependency.
 * Only the subset Gatehouse actually touches is declared, but the
 * EFI_BOOT_SERVICES table is laid out in full order so that member offsets
 * match the firmware's real table.
 */
#ifndef GATEHOUSE_EFI_H
#define GATEHOUSE_EFI_H

typedef unsigned char      UINT8;
typedef unsigned short     UINT16;
typedef unsigned int       UINT32;
typedef unsigned long long UINT64;
typedef signed short       INT16;
typedef signed long long   INT64;
typedef unsigned long long UINTN;
typedef signed long long   INTN;
typedef unsigned char      BOOLEAN;
typedef unsigned short     CHAR16;
typedef char               CHAR8;
typedef void               VOID;

typedef VOID        *EFI_HANDLE;
typedef UINTN        EFI_STATUS;
typedef UINT64       EFI_PHYSICAL_ADDRESS;
typedef UINT64       EFI_VIRTUAL_ADDRESS;

#define EFIAPI
#define IN
#define OUT
#define OPTIONAL

#define EFI_SUCCESS          ((EFI_STATUS)0)
#define EFI_LOAD_ERROR       ((EFI_STATUS)1)
#define EFI_INVALID_PARAMETER ((EFI_STATUS)2)
#define EFI_UNSUPPORTED      ((EFI_STATUS)3)
#define EFI_BUFFER_TOO_SMALL ((EFI_STATUS)(0x8000000000000005ULL))
#define EFI_NOT_FOUND        ((EFI_STATUS)(0x800000000000000eULL))
#define EFI_ERROR(s)         (((INT64)(s)) < 0)
#define EFIERR(x)            ((EFI_STATUS)(0x8000000000000000ULL | (x)))

typedef struct {
	UINT32 Data1;
	UINT16 Data2;
	UINT16 Data3;
	UINT8  Data4[8];
} EFI_GUID;

typedef struct {
	UINT64 Signature;
	UINT32 Revision;
	UINT32 HeaderSize;
	UINT32 CRC32;
	UINT32 Reserved;
} EFI_TABLE_HEADER;

typedef enum {
	AllocateAnyPages,
	AllocateMaxAddress,
	AllocateAddress,
	MaxAllocateType
} EFI_ALLOCATE_TYPE;

typedef enum {
	EfiReservedMemoryType,
	EfiLoaderCode,
	EfiLoaderData,
	EfiBootServicesCode,
	EfiBootServicesData,
	EfiRuntimeServicesCode,
	EfiRuntimeServicesData,
	EfiConventionalMemory,
	EfiUnusableMemory,
	EfiACPIReclaimMemory,
	EfiACPIMemoryNVS,
	EfiMemoryMappedIO,
	EfiMemoryMappedIOPortSpace,
	EfiPalCode,
	EfiPersistentMemory,
	EfiMaxMemoryType
} EFI_MEMORY_TYPE;

typedef struct {
	UINT32 Type;
	UINT32 Pad;
	EFI_PHYSICAL_ADDRESS PhysicalStart;
	EFI_VIRTUAL_ADDRESS  VirtualStart;
	UINT64 NumberOfPages;
	UINT64 Attribute;
} EFI_MEMORY_DESCRIPTOR;

typedef struct {
	EFI_GUID VendorGuid;
	VOID    *VendorTable;
} EFI_CONFIGURATION_TABLE;

typedef struct {
	UINT16 ScanCode;
	CHAR16 UnicodeChar;
} EFI_INPUT_KEY;

typedef struct EFI_SIMPLE_TEXT_INPUT_PROTOCOL EFI_SIMPLE_TEXT_INPUT_PROTOCOL;
struct EFI_SIMPLE_TEXT_INPUT_PROTOCOL {
	EFI_STATUS (EFIAPI *Reset)(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *, BOOLEAN);
	EFI_STATUS (EFIAPI *ReadKeyStroke)(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *,
	    EFI_INPUT_KEY *);
	VOID *WaitForKey;
};

/* EFI_SIMPLE_POINTER_PROTOCOL (UEFI 2.10 section 12.5). */
typedef signed int INT32;
typedef struct {
	UINT64 ResolutionX;
	UINT64 ResolutionY;
	UINT64 ResolutionZ;
	BOOLEAN LeftButton;
	BOOLEAN RightButton;
	UINTN AbsoluteMinX;
	UINTN AbsoluteMinY;
	UINTN AbsoluteMinZ;
	UINTN AbsoluteMaxX;
	UINTN AbsoluteMaxY;
	UINTN AbsoluteMaxZ;
	UINT32 Attribute;
} EFI_SIMPLE_POINTER_MODE;

typedef struct {
	INT32 RelativeMovementX;
	INT32 RelativeMovementY;
	INT32 RelativeMovementZ;
	BOOLEAN LeftButton;
	BOOLEAN RightButton;
} EFI_SIMPLE_POINTER_STATE;

typedef struct EFI_SIMPLE_POINTER_PROTOCOL EFI_SIMPLE_POINTER_PROTOCOL;
struct EFI_SIMPLE_POINTER_PROTOCOL {
	EFI_STATUS (EFIAPI *Reset)(EFI_SIMPLE_POINTER_PROTOCOL *, BOOLEAN);
	EFI_STATUS (EFIAPI *GetState)(EFI_SIMPLE_POINTER_PROTOCOL *,
	    EFI_SIMPLE_POINTER_STATE *);
	VOID *WaitForInput;
	EFI_SIMPLE_POINTER_MODE *Mode;
};

/* EFI_ABSOLUTE_POINTER_PROTOCOL (UEFI 2.10 section 12.7), used by USB
 * tablets/touchpads such as QEMU's usb-tablet. */
typedef struct {
	UINT64 CurrentX;
	UINT64 CurrentY;
	UINT64 CurrentZ;
	BOOLEAN LeftButton;
	BOOLEAN RightButton;
} EFI_ABSOLUTE_POINTER_STATE;

typedef struct {
	UINT64 AbsoluteMinX;
	UINT64 AbsoluteMinY;
	UINT64 AbsoluteMinZ;
	UINT64 AbsoluteMaxX;
	UINT64 AbsoluteMaxY;
	UINT64 AbsoluteMaxZ;
	UINT32 Attributes;
} EFI_ABSOLUTE_POINTER_MODE;

typedef struct EFI_ABSOLUTE_POINTER_PROTOCOL EFI_ABSOLUTE_POINTER_PROTOCOL;
struct EFI_ABSOLUTE_POINTER_PROTOCOL {
	EFI_STATUS (EFIAPI *Reset)(EFI_ABSOLUTE_POINTER_PROTOCOL *, BOOLEAN);
	EFI_STATUS (EFIAPI *GetState)(EFI_ABSOLUTE_POINTER_PROTOCOL *,
	    EFI_ABSOLUTE_POINTER_STATE *);
	VOID *WaitForInput;
	EFI_ABSOLUTE_POINTER_MODE *Mode;
};

typedef struct EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL;
struct EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL {
	VOID *Reset;
	EFI_STATUS (EFIAPI *OutputString)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *, CHAR16 *);
	VOID *TestString;
	VOID *QueryMode;
	VOID *SetMode;
	VOID *SetAttribute;
	VOID *ClearScreen;
	VOID *SetCursorPosition;
	EFI_STATUS (EFIAPI *EnableCursor)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *, BOOLEAN);
	VOID *Mode;
};

typedef struct EFI_BOOT_SERVICES EFI_BOOT_SERVICES;
struct EFI_BOOT_SERVICES {
	EFI_TABLE_HEADER Hdr;
	/* Task Priority Services */
	VOID *RaiseTPL;
	VOID *RestoreTPL;
	/* Memory Services */
	EFI_STATUS (EFIAPI *AllocatePages)(EFI_ALLOCATE_TYPE, EFI_MEMORY_TYPE, UINTN, EFI_PHYSICAL_ADDRESS *);
	EFI_STATUS (EFIAPI *FreePages)(EFI_PHYSICAL_ADDRESS, UINTN);
	EFI_STATUS (EFIAPI *GetMemoryMap)(UINTN *, EFI_MEMORY_DESCRIPTOR *, UINTN *, UINTN *, UINT32 *);
	EFI_STATUS (EFIAPI *AllocatePool)(EFI_MEMORY_TYPE, UINTN, VOID **);
	EFI_STATUS (EFIAPI *FreePool)(VOID *);
	/* Event & Timer Services */
	VOID *CreateEvent;
	VOID *SetTimer;
	VOID *WaitForEvent;
	VOID *SignalEvent;
	VOID *CloseEvent;
	VOID *CheckEvent;
	/* Protocol Handler Services */
	VOID *InstallProtocolInterface;
	VOID *ReinstallProtocolInterface;
	VOID *UninstallProtocolInterface;
	EFI_STATUS (EFIAPI *HandleProtocol)(EFI_HANDLE, EFI_GUID *, VOID **);
	VOID *Reserved;
	VOID *RegisterProtocolNotify;
	VOID *LocateHandle;
	VOID *LocateDevicePath;
	VOID *InstallConfigurationTable;
	/* Image Services */
	EFI_STATUS (EFIAPI *LoadImage)(BOOLEAN, EFI_HANDLE, VOID *,
	    VOID *, UINTN, EFI_HANDLE *);
	EFI_STATUS (EFIAPI *StartImage)(EFI_HANDLE, UINTN *, CHAR16 **);
	EFI_STATUS (EFIAPI *Exit)(EFI_HANDLE, EFI_STATUS, UINTN, CHAR16 *);
	EFI_STATUS (EFIAPI *UnloadImage)(EFI_HANDLE);
	EFI_STATUS (EFIAPI *ExitBootServices)(EFI_HANDLE, UINTN);
	VOID *GetNextMonotonicCount;
	EFI_STATUS (EFIAPI *Stall)(UINTN);
	VOID *SetWatchdogTimer;
	/* DriverSupport Services */
	VOID *ConnectController;
	VOID *DisconnectController;
	/* Open and Close Protocol Services */
	VOID *OpenProtocol;
	VOID *CloseProtocol;
	VOID *OpenProtocolInformation;
	/* Library Services */
	VOID *ProtocolsPerHandle;
	EFI_STATUS (EFIAPI *LocateHandleBuffer)(UINT32, EFI_GUID *, VOID *, UINTN *, EFI_HANDLE **);
	EFI_STATUS (EFIAPI *LocateProtocol)(EFI_GUID *, VOID *, VOID **);
	VOID *InstallMultipleProtocolInterfaces;
	VOID *UninstallMultipleProtocolInterfaces;
	VOID *CalculateCrc32;
	VOID *CopyMem;
	VOID *SetMem;
	VOID *CreateEventEx;
};

/* EFI_RUNTIME_SERVICES (leading layout through ResetSystem).  Only
 * ResetSystem is called by Gatehouse; the full table order is kept so the
 * member lands at the firmware's real offset. */
typedef struct {
	UINT16 Year;
	UINT8 Month;
	UINT8 Day;
	UINT8 Hour;
	UINT8 Minute;
	UINT8 Second;
	UINT8 Pad1;
	UINT32 Nanosecond;
	INT16 TimeZone;
	UINT8 Daylight;
	UINT8 Pad2;
} EFI_TIME;

#define EFI_RESET_COLD       0
#define EFI_RESET_WARM       1
#define EFI_RESET_SHUTDOWN   2
#define EFI_RESET_PLATFORM   3

typedef struct EFI_RUNTIME_SERVICES EFI_RUNTIME_SERVICES;
struct EFI_RUNTIME_SERVICES {
	EFI_TABLE_HEADER Hdr;
	/* Time Services */
	VOID *GetTime;
	VOID *SetTime;
	VOID *GetWakeupTime;
	VOID *SetWakeupTime;
	/* Virtual Memory Services */
	VOID *SetVirtualAddressMap;
	VOID *ConvertPointer;
	/* Variable Services */
	VOID *GetVariable;
	VOID *GetNextVariableName;
	VOID *SetVariable;
	/* Miscellaneous Services */
	VOID *GetNextHighMonotonicCount;
	VOID (EFIAPI *ResetSystem)(UINT32, EFI_STATUS, UINTN, VOID *);
	/* UEFI 2.0 Capsule Services */
	VOID *UpdateCapsule;
	VOID *QueryCapsuleCapabilities;
	/* Miscellaneous UEFI 2.0 Service */
	VOID *QueryVariableInfo;
};

typedef struct EFI_SYSTEM_TABLE EFI_SYSTEM_TABLE;
struct EFI_SYSTEM_TABLE {
	EFI_TABLE_HEADER Hdr;
	CHAR16 *FirmwareVendor;
	UINT32 FirmwareRevision;
	UINT32 _pad;
	EFI_HANDLE ConsoleInHandle;
	EFI_SIMPLE_TEXT_INPUT_PROTOCOL *ConIn;
	EFI_HANDLE ConsoleOutHandle;
	EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *ConOut;
	EFI_HANDLE StandardErrorHandle;
	VOID *StdErr;
	EFI_RUNTIME_SERVICES *RuntimeServices;
	EFI_BOOT_SERVICES *BootServices;
	UINTN NumberOfTableEntries;
	EFI_CONFIGURATION_TABLE *ConfigurationTable;
};

/* ---- EFI_FILE_PROTOCOL ---- */
#define EFI_FILE_MODE_READ  0x0000000000000001ULL
#define EFI_FILE_MODE_WRITE 0x0000000000000002ULL
#define EFI_FILE_MODE_CREATE 0x8000000000000000ULL

typedef struct EFI_FILE_PROTOCOL EFI_FILE_PROTOCOL;
typedef EFI_STATUS (EFIAPI *EFI_FILE_OPEN)(EFI_FILE_PROTOCOL *, EFI_FILE_PROTOCOL **, CHAR16 *, UINT64, UINT64);
typedef EFI_STATUS (EFIAPI *EFI_FILE_CLOSE)(EFI_FILE_PROTOCOL *);
typedef EFI_STATUS (EFIAPI *EFI_FILE_DELETE)(EFI_FILE_PROTOCOL *);
typedef EFI_STATUS (EFIAPI *EFI_FILE_READ)(EFI_FILE_PROTOCOL *, UINTN *, VOID *);
typedef EFI_STATUS (EFIAPI *EFI_FILE_WRITE)(EFI_FILE_PROTOCOL *, UINTN *, VOID *);
typedef EFI_STATUS (EFIAPI *EFI_FILE_SET_POSITION)(EFI_FILE_PROTOCOL *, UINT64);
typedef EFI_STATUS (EFIAPI *EFI_FILE_GET_INFO)(EFI_FILE_PROTOCOL *, EFI_GUID *, UINTN *, VOID *);
typedef EFI_STATUS (EFIAPI *EFI_FILE_SET_INFO)(EFI_FILE_PROTOCOL *, EFI_GUID *, UINTN, VOID *);
typedef EFI_STATUS (EFIAPI *EFI_FILE_FLUSH)(EFI_FILE_PROTOCOL *);
struct EFI_FILE_PROTOCOL {
	UINT64 Revision;
	EFI_FILE_OPEN     Open;
	EFI_FILE_CLOSE    Close;
	EFI_FILE_DELETE   Delete;
	EFI_FILE_READ     Read;
	EFI_FILE_WRITE    Write;
	VOID             *GetPosition;
	EFI_FILE_SET_POSITION SetPosition;
	EFI_FILE_GET_INFO GetInfo;
	EFI_FILE_SET_INFO SetInfo;
	EFI_FILE_FLUSH    Flush;
};

typedef struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;
struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL {
	UINT64 Revision;
	EFI_STATUS (EFIAPI *OpenVolume)(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *, EFI_FILE_PROTOCOL **);
};

typedef struct {
	UINT64   Size;
	UINT64   FileSize;
	UINT64   PhysicalSize;
	UINT8    CreateTime[16];
	UINT8    LastAccessTime[16];
	UINT8    ModificationTime[16];
	UINT64   Attribute;
	CHAR16   FileName[1];
} EFI_FILE_INFO;

#define EFI_GUID_INIT(a,b,c,d0,d1,d2,d3,d4,d5,d6,d7) { a, b, c, { d0,d1,d2,d3,d4,d5,d6,d7 } }
#define EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID \
	EFI_GUID_INIT(0x964e5b22,0x6459,0x11d2,0x8e,0x39,0x00,0xa0,0xc9,0x69,0x72,0x3b)
#define EFI_FILE_INFO_ID \
	EFI_GUID_INIT(0x09576e92,0x6d3f,0x11d2,0x8e,0x39,0x00,0xa0,0xc9,0x69,0x72,0x3b)
#define EFI_LOADED_IMAGE_PROTOCOL_GUID \
	EFI_GUID_INIT(0x5b1b31a1,0x9562,0x11d2,0x8e,0x3f,0x00,0xa0,0xc9,0x69,0x72,0x3b)
#define EFI_MEMORY_ATTRIBUTE_PROTOCOL_GUID \
	EFI_GUID_INIT(0xf4560cf6,0x40ec,0x4b4a,0xa1,0x92,0xbf,0x1d,0x17,0x90,0xb7,0x71)
#define EFI_DXE_SERVICES_TABLE_GUID \
	EFI_GUID_INIT(0x05ad34ba,0x6f02,0x4da2,0x92,0x14,0x00,0x87,0xc1,0x97,0xcf,0x76)

/*
 * PI EFI_DXE_SERVICES.  Only the leading fields are declared, but they are in
 * spec order so SetMemorySpaceAttributes lands on the correct offset.
 */
typedef struct {
	EFI_TABLE_HEADER Hdr;
	VOID *AddMemorySpace;
	VOID *AllocateMemorySpace;
	VOID *FreeMemorySpace;
	VOID *RemoveMemorySpace;
	VOID *GetMemorySpaceDescriptor;
	EFI_STATUS (EFIAPI *SetMemorySpaceAttributes)(EFI_PHYSICAL_ADDRESS, UINT64, UINT64);
	VOID *GetMemorySpaceMap;
	VOID *AddMemorySpaceAttributes;
	VOID *GetMemorySpaceAttributes;
} EFI_DXE_SERVICES;

/* EFI_MEMORY_* attribute bits (UEFI 2.10 table 8) */
#define EFI_MEMORY_UC            0x0000000000000001ULL
#define EFI_MEMORY_WC            0x0000000000000002ULL
#define EFI_MEMORY_WT            0x0000000000000004ULL
#define EFI_MEMORY_WB            0x0000000000000008ULL
#define EFI_MEMORY_XP            0x0000000000004000ULL
#define EFI_MEMORY_RO            0x0000000000020000ULL

typedef struct {
	EFI_STATUS (EFIAPI *GetMemoryAttributes)(VOID *, UINT64, UINT64, UINT64 *);
	EFI_STATUS (EFIAPI *SetMemoryAttributes)(VOID *, UINT64, UINT64, UINT64);
	EFI_STATUS (EFIAPI *ClearMemoryAttributes)(VOID *, UINT64, UINT64, UINT64);
} EFI_MEMORY_ATTRIBUTE_PROTOCOL;

/*
 * EFI_GRAPHICS_OUTPUT_PROTOCOL (UEFI 2.10 section 12.9).  Gatehouse publishes
 * the firmware framebuffer to XNU through boot_args.Video, so that the kernel's
 * early boot graphics (Apple logo and progress bar) have somewhere to draw
 * when config.txt asks for them.
 */
typedef enum {
	PixelRedGreenBlueReserved8BitPerColor,
	PixelBlueGreenRedReserved8BitPerColor,
	PixelBitMask,
	PixelBltOnly,
	PixelFormatMax
} EFI_GRAPHICS_PIXEL_FORMAT;

typedef struct {
	UINT32 RedMask;
	UINT32 GreenMask;
	UINT32 BlueMask;
	UINT32 ReservedMask;
} EFI_PIXEL_BITMASK;

typedef struct {
	UINT8 Blue;
	UINT8 Green;
	UINT8 Red;
	UINT8 Reserved;
} EFI_GRAPHICS_OUTPUT_BLT_PIXEL;

typedef enum {
	EfiBltVideoFill = 0,
	EfiBltVideoToBltBuffer = 1,
	EfiBltBufferToVideo = 2,
	EfiBltVideoToVideo = 3,
	EfiGraphicsOutputBltOperationMax
} EFI_GRAPHICS_OUTPUT_BLT_OPERATION;

typedef struct {
	UINT32                    Version;
	UINT32                    HorizontalResolution;
	UINT32                    VerticalResolution;
	EFI_GRAPHICS_PIXEL_FORMAT PixelFormat;
	EFI_PIXEL_BITMASK         PixelInformation;
	UINT32                    PixelsPerScanLine;
} EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;

typedef struct {
	UINT32                                MaxMode;
	UINT32                                Mode;
	EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Info;
	UINTN                                 SizeOfInfo;
	EFI_PHYSICAL_ADDRESS                  FrameBufferBase;
	UINTN                                 FrameBufferSize;
} EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE;

typedef struct EFI_GRAPHICS_OUTPUT_PROTOCOL EFI_GRAPHICS_OUTPUT_PROTOCOL;
struct EFI_GRAPHICS_OUTPUT_PROTOCOL {
	EFI_STATUS (EFIAPI *QueryMode)(EFI_GRAPHICS_OUTPUT_PROTOCOL *, UINT32,
	    UINTN *, EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **);
	EFI_STATUS (EFIAPI *SetMode)(EFI_GRAPHICS_OUTPUT_PROTOCOL *, UINT32);
	EFI_STATUS (EFIAPI *Blt)(EFI_GRAPHICS_OUTPUT_PROTOCOL *,
	    EFI_GRAPHICS_OUTPUT_BLT_PIXEL *, EFI_GRAPHICS_OUTPUT_BLT_OPERATION,
	    UINTN, UINTN, UINTN, UINTN, UINTN, UINTN, UINTN);
	EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *Mode;
};

#define EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID \
	EFI_GUID_INIT(0x9042a9de,0x23dc,0x4a38,0x96,0xfb,0x7a,0xde,0xd0,0x80,0x51,0x6a)

/* EFI_BLOCK_IO_PROTOCOL: just enough to ask whether a volume is removable. */
typedef struct {
	UINT32 MediaId;
	BOOLEAN RemovableMedia;
	BOOLEAN MediaPresent;
	BOOLEAN LogicalPartition;
	BOOLEAN ReadOnly;
	BOOLEAN WriteCaching;
	UINT32 BlockSize;
	UINT32 IoAlign;
	UINT64 LastBlock;
} EFI_BLOCK_IO_MEDIA;

typedef struct EFI_BLOCK_IO_PROTOCOL EFI_BLOCK_IO_PROTOCOL;
struct EFI_BLOCK_IO_PROTOCOL {
	UINT64 Revision;
	EFI_BLOCK_IO_MEDIA *Media;
	VOID *Reset;
	VOID *ReadBlocks;
	VOID *WriteBlocks;
	VOID *FlushBlocks;
};

#define EFI_BLOCK_IO_PROTOCOL_GUID \
	EFI_GUID_INIT(0x964e5b21,0x6459,0x11d2,0x8e,0x39,0x00,0xa0,0xc9,0x69,0x72,0x3b)

/* EFI_PCI_IO_PROTOCOL (UEFI 2.10 section 14.4), enough for HDA discovery and
 * BAR register access.  The layout is spec order; only Pci, Mem and the DMA
 * Map helpers are used. */
typedef enum {
	EfiPciIoWidthUint8 = 0,
	EfiPciIoWidthUint16,
	EfiPciIoWidthUint32,
	EfiPciIoWidthUint64,
	EfiPciIoWidthFifoUint8,
	EfiPciIoWidthFifoUint16,
	EfiPciIoWidthFifoUint32,
	EfiPciIoWidthFifoUint64,
	EfiPciIoWidthFillUint8,
	EfiPciIoWidthFillUint16,
	EfiPciIoWidthFillUint32,
	EfiPciIoWidthFillUint64,
	EfiPciIoWidthMaximum
} EFI_PCI_IO_WIDTH;

typedef enum {
	EfiPciIoOperationBusMasterRead = 0,
	EfiPciIoOperationBusMasterWrite,
	EfiPciIoOperationBusMasterCommonBuffer,
	EfiPciIoOperationMaximum
} EFI_PCI_IO_PROTOCOL_OPERATION;

typedef struct EFI_PCI_IO_PROTOCOL EFI_PCI_IO_PROTOCOL;
typedef EFI_STATUS (EFIAPI *EFI_PCI_IO_PROTOCOL_MEM)(EFI_PCI_IO_PROTOCOL *,
    EFI_PCI_IO_WIDTH, UINT8, UINT64, UINTN, VOID *);
typedef EFI_STATUS (EFIAPI *EFI_PCI_IO_PROTOCOL_CONFIG)(EFI_PCI_IO_PROTOCOL *,
    EFI_PCI_IO_WIDTH, UINT32, UINTN, VOID *);
typedef EFI_STATUS (EFIAPI *EFI_PCI_IO_PROTOCOL_MAP)(EFI_PCI_IO_PROTOCOL *,
    EFI_PCI_IO_PROTOCOL_OPERATION, VOID *, UINTN *, EFI_PHYSICAL_ADDRESS *,
    VOID **);
typedef EFI_STATUS (EFIAPI *EFI_PCI_IO_PROTOCOL_UNMAP)(EFI_PCI_IO_PROTOCOL *,
    VOID *);

typedef struct {
	EFI_PCI_IO_PROTOCOL_MEM Read;
	EFI_PCI_IO_PROTOCOL_MEM Write;
} EFI_PCI_IO_PROTOCOL_ACCESS;

typedef struct {
	EFI_PCI_IO_PROTOCOL_CONFIG Read;
	EFI_PCI_IO_PROTOCOL_CONFIG Write;
} EFI_PCI_IO_PROTOCOL_CONFIG_ACCESS;

typedef EFI_STATUS (EFIAPI *EFI_PCI_IO_PROTOCOL_POLL_IO_MEM)(
    EFI_PCI_IO_PROTOCOL *, EFI_PCI_IO_WIDTH, UINT8, UINT64, UINT64,
    UINT64, UINT64, UINT64 *);

struct EFI_PCI_IO_PROTOCOL {
	EFI_PCI_IO_PROTOCOL_POLL_IO_MEM PollMem;
	EFI_PCI_IO_PROTOCOL_POLL_IO_MEM PollIo;
	EFI_PCI_IO_PROTOCOL_ACCESS Mem;
	EFI_PCI_IO_PROTOCOL_ACCESS Io;
	EFI_PCI_IO_PROTOCOL_CONFIG_ACCESS Pci;
	EFI_PCI_IO_PROTOCOL_ACCESS CopyMem;
	EFI_PCI_IO_PROTOCOL_MAP Map;
	EFI_PCI_IO_PROTOCOL_UNMAP Unmap;
	VOID *AllocateBuffer;
	VOID *FreeBuffer;
	VOID *Flush;
	VOID *GetLocation;
	VOID *Attributes;
	VOID *GetBarAttributes;
	VOID *SetBarAttributes;
	UINT64 RomSize;
	VOID *RomImage;
};

#define EFI_PCI_IO_PROTOCOL_GUID \
	EFI_GUID_INIT(0x4cf5b200,0x68b8,0x4ca5,0x9e,0xec,0xb2,0x3e,0x3f,0x50,0x02,0x9a)

typedef struct {
	UINT32 Revision;
	EFI_HANDLE ParentHandle;
	EFI_SYSTEM_TABLE *SystemTable;
	EFI_HANDLE DeviceHandle;
	VOID *FilePath;
	VOID *Reserved;
	UINT32 LoadOptionsSize;
	VOID *LoadOptions;
	VOID *ImageBase;
	UINT64 ImageSize;
	EFI_MEMORY_TYPE ImageCodeType;
	EFI_MEMORY_TYPE ImageDataType;
	VOID *Unload;
	void *pad_image_handle; /* EFI_HANDLE ImageHandle in newer revs */
} EFI_LOADED_IMAGE;

#endif /* GATEHOUSE_EFI_H */
