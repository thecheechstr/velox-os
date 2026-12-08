/*
 * Velox OS - minimal self-contained UEFI definitions.
 *
 * Struct layouts and function signatures verified against the official
 * EDK2 headers (MdePkg/Include/Uefi/UefiSpec.h, Protocol/SimpleText*.h).
 * No external dependencies: this is the entire UEFI surface the kernel uses.
 */
#pragma once

#include <stdint.h>

/* ------------------------------------------------------------------ */
/* UEFI basic types (x86-64: UINTN is 64 bit)                          */
/* ------------------------------------------------------------------ */
typedef uint8_t   BOOLEAN;
typedef int8_t    INT8;    typedef uint8_t   UINT8;
typedef int16_t   INT16;   typedef uint16_t  UINT16;
typedef int32_t   INT32;   typedef uint32_t  UINT32;
typedef int64_t   INT64;   typedef uint64_t  UINT64;
typedef uint64_t  UINTN;   typedef int64_t   INTN;
typedef uint16_t  CHAR16;                       /* UTF-16 code unit   */
typedef uint64_t  EFI_PHYSICAL_ADDRESS;
typedef uint64_t  EFI_VIRTUAL_ADDRESS;
typedef uint64_t  EFI_TPL;

typedef UINTN     EFI_STATUS;
typedef void     *EFI_HANDLE;
typedef void     *EFI_EVENT;

#ifndef NULL
#define NULL ((void *)0)
#endif
#ifndef TRUE
#define TRUE  1
#endif
#ifndef FALSE
#define FALSE 0
#endif

/* ------------------------------------------------------------------ */
/* Status codes: ENCODE_ERROR(n) == (1<<63)|n                          */
/* ------------------------------------------------------------------ */
#define EFI_SUCCESS             ((EFI_STATUS)0)
#define EFI_LOAD_ERROR          ((EFI_STATUS)0x8000000000000001ULL)
#define EFI_INVALID_PARAMETER   ((EFI_STATUS)0x8000000000000002ULL)
#define EFI_UNSUPPORTED         ((EFI_STATUS)0x8000000000000003ULL)
#define EFI_BAD_BUFFER_SIZE     ((EFI_STATUS)0x8000000000000004ULL)
#define EFI_BUFFER_TOO_SMALL    ((EFI_STATUS)0x8000000000000005ULL)
#define EFI_NOT_READY           ((EFI_STATUS)0x8000000000000006ULL)
#define EFI_DEVICE_ERROR        ((EFI_STATUS)0x8000000000000007ULL)
#define EFI_OUT_OF_RESOURCES    ((EFI_STATUS)0x8000000000000009ULL)

/* event / TPL constants */
#define EVT_TIMER               0x80000000u
#define TPL_APPLICATION         4

/* ------------------------------------------------------------------ */
/* Core structures                                                     */
/* ------------------------------------------------------------------ */
typedef struct {
    UINT64 Signature;
    UINT32 Revision;
    UINT32 HeaderSize;
    UINT32 Crc32;
    UINT32 Reserved;
} EFI_TABLE_HEADER;

typedef struct {
    UINT16 ScanCode;
    CHAR16 UnicodeChar;
} EFI_INPUT_KEY;

/* EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL (offsets verified vs EDK2) */
typedef EFI_STATUS (*EFI_TEXT_RESET)(void *, BOOLEAN);
typedef EFI_STATUS (*EFI_TEXT_STRING)(void *, CHAR16 *);
typedef EFI_STATUS (*EFI_TEXT_TEST_STRING)(void *, CHAR16 *);
typedef EFI_STATUS (*EFI_TEXT_QUERY_MODE)(void *, INT32, UINTN *, UINTN *, UINTN *);
typedef EFI_STATUS (*EFI_TEXT_SET_MODE)(void *, INT32);
typedef EFI_STATUS (*EFI_TEXT_SET_ATTRIBUTE)(void *, INTN);
typedef EFI_STATUS (*EFI_TEXT_CLEAR_SCREEN)(void *);
typedef EFI_STATUS (*EFI_TEXT_SET_CURSOR_POSITION)(void *, UINTN, UINTN);
typedef EFI_STATUS (*EFI_TEXT_ENABLE_CURSOR)(void *, BOOLEAN);

typedef struct {
    INT32 MaxMode;
    INT32 Mode;
    INT32 Attribute;
    INT32 CursorColumn;
    INT32 CursorRow;
    BOOLEAN CursorVisible;
} EFI_TEXT_MODE;

typedef struct {
    EFI_TEXT_RESET                Reset;             /* 0x00 */
    EFI_TEXT_STRING               OutputString;      /* 0x08 */
    EFI_TEXT_TEST_STRING          TestString;        /* 0x10 */
    EFI_TEXT_QUERY_MODE           QueryMode;         /* 0x18 */
    EFI_TEXT_SET_MODE             SetMode;           /* 0x20 */
    EFI_TEXT_SET_ATTRIBUTE        SetAttribute;      /* 0x28 */
    EFI_TEXT_CLEAR_SCREEN         ClearScreen;       /* 0x30 */
    EFI_TEXT_SET_CURSOR_POSITION  SetCursorPosition; /* 0x38 */
    EFI_TEXT_ENABLE_CURSOR        EnableCursor;      /* 0x40 */
    EFI_TEXT_MODE                *Mode;              /* 0x48 */
} EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL;

/* EFI_SIMPLE_TEXT_INPUT_PROTOCOL */
typedef EFI_STATUS (*EFI_INPUT_RESET)(void *, BOOLEAN);
typedef EFI_STATUS (*EFI_INPUT_READ_KEY)(void *, EFI_INPUT_KEY *);

typedef struct {
    EFI_INPUT_RESET     Reset;          /* 0x00 */
    EFI_INPUT_READ_KEY  ReadKeyStroke;  /* 0x08 */
    EFI_EVENT           WaitForKey;     /* 0x10 */
} EFI_SIMPLE_TEXT_INPUT_PROTOCOL;

/* Memory map descriptor (natural alignment on x64; walk by DescriptorSize) */
typedef struct {
    UINT32               Type;
    EFI_PHYSICAL_ADDRESS PhysicalStart;
    EFI_VIRTUAL_ADDRESS  VirtualStart;
    UINT64               NumberOfPages;
    UINT64               Attribute;
} EFI_MEMORY_DESCRIPTOR;

/* EFI_MEMORY_TYPE values (stable since UEFI 1.0) */
#define MEM_RESERVED             0
#define MEM_LOADER_CODE          1
#define MEM_LOADER_DATA          2
#define MEM_BOOT_SERVICES_CODE   3
#define MEM_BOOT_SERVICES_DATA   4
#define MEM_RT_CODE              5
#define MEM_RT_DATA              6
#define MEM_CONVENTIONAL         7
#define MEM_UNUSABLE             8
#define MEM_ACPI_RECLAIM         9
#define MEM_ACPI_NVS            10
#define MEM_MMIO                11
#define MEM_MMIO_PORT           12
#define MEM_PAL_CODE            13
#define MEM_PERSISTENT          14

/* ------------------------------------------------------------------ */
/* Graphics Output Protocol (GOP) - used by the v0.2 graphical console */
/* Layouts verified against EDK2 MdePkg/Include/Protocol/GraphicsOutput.h */
/* ------------------------------------------------------------------ */
typedef struct {
    UINT32 Data1;
    UINT16 Data2;
    UINT16 Data3;
    UINT8  Data4[8];
} EFI_GUID;

#define EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID \
    { 0x9042a9de, 0x23dc, 0x4a38, \
      { 0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a } }

/* pixel format enum: 0=RGBX 1=BGRX 2=BitMask 3=BltOnly (no framebuffer) */
typedef struct {
    UINT32 RedMask;
    UINT32 GreenMask;
    UINT32 BlueMask;
    UINT32 ReservedMask;
} EFI_PIXEL_BITMASK;

typedef struct {
    UINT32 Version;               /* 0x00 */
    UINT32 HorizontalResolution;  /* 0x04 */
    UINT32 VerticalResolution;    /* 0x08 */
    UINT32 PixelFormat;           /* 0x0C */
    EFI_PIXEL_BITMASK PixelInformation; /* 0x10 */
    UINT32 PixelsPerScanLine;     /* 0x20 */
} EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;

typedef struct {
    UINT32 MaxMode;               /* 0x00 */
    UINT32 Mode;                  /* 0x04 */
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Info;  /* 0x08 */
    UINTN  SizeOfInfo;            /* 0x10 */
    UINT64 FrameBufferBase;       /* 0x18 */
    UINTN  FrameBufferSize;       /* 0x20 */
} EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE;

typedef EFI_STATUS (*EFI_GOP_QUERY_MODE)(void *, UINT32, UINTN *,
                                         EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **);
typedef EFI_STATUS (*EFI_GOP_SET_MODE)(void *, UINT32);
typedef EFI_STATUS (*EFI_GOP_BLT)(void *, void *, UINT32, UINTN, UINTN,
                                  UINTN, UINTN, UINTN, UINTN);

typedef struct {
    EFI_GOP_QUERY_MODE QueryMode;   /* 0x00 */
    EFI_GOP_SET_MODE   SetMode;     /* 0x08 */
    EFI_GOP_BLT        Blt;         /* 0x10 */
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *Mode;  /* 0x18 */
} EFI_GRAPHICS_OUTPUT_PROTOCOL;

/* ------------------------------------------------------------------ */
/* EDID protocols - installed on the GPU child handle by firmware that */
/* exposes the monitor's EDID. Used at boot to pick a displayable      */
/* (native) mode. GUIDs/struct per UEFI spec 2.5+ s11.9.               */
/* ------------------------------------------------------------------ */
#define EFI_EDID_ACTIVE_PROTOCOL_GUID \
    { 0xbd8c1056, 0x9f36, 0x44ec, \
      { 0x92, 0xa8, 0xa6, 0x33, 0x7f, 0x81, 0x79, 0x86 } }
#define EFI_EDID_DISCOVERED_PROTOCOL_GUID \
    { 0x1c0c34f6, 0xd380, 0x41fa, \
      { 0xa0, 0x49, 0x8a, 0xd0, 0x6c, 0x1a, 0x66, 0xaa } }

typedef struct {
    UINT32 SizeOfEdid;
    UINT8 *Edid;
} EFI_EDID_PROTOCOL;

typedef EFI_STATUS (*EFI_HANDLE_PROTOCOL)(void *handle, EFI_GUID *protocol,
                                          void **interface);

/* ------------------------------------------------------------------ */
/* Boot services (only the members Velox uses; offsets verified)       */
/* ------------------------------------------------------------------ */
typedef EFI_STATUS (*EFI_ALLOCATE_PAGES)(UINTN, UINTN, UINTN, EFI_PHYSICAL_ADDRESS *);
typedef EFI_STATUS (*EFI_FREE_PAGES)(EFI_PHYSICAL_ADDRESS, UINTN);
typedef EFI_STATUS (*EFI_GET_MEMORY_MAP)(UINTN *, EFI_MEMORY_DESCRIPTOR *,
                                         UINTN *, UINTN *, UINT32 *);
typedef EFI_STATUS (*EFI_ALLOCATE_POOL)(UINT32 pool_type, UINTN size, void **buffer);
typedef EFI_STATUS (*EFI_FREE_POOL)(void *);
typedef EFI_STATUS (*EFI_CREATE_EVENT)(UINTN, EFI_TPL, void *, void *, EFI_EVENT *);
typedef EFI_STATUS (*EFI_SET_TIMER)(EFI_EVENT, UINT32 type, UINT64 trigger_time);
typedef EFI_STATUS (*EFI_WAIT_FOR_EVENT)(UINTN, EFI_EVENT *, UINTN *);
typedef EFI_STATUS (*EFI_SIGNAL_EVENT)(EFI_EVENT);
typedef EFI_STATUS (*EFI_CLOSE_EVENT)(EFI_EVENT);
typedef EFI_STATUS (*EFI_CHECK_EVENT)(EFI_EVENT);
typedef EFI_STATUS (*EFI_LOCATE_HANDLE_BUFFER)(UINT32, EFI_GUID *, void *,
                                               UINTN *, EFI_HANDLE **);
/* WatchdogTimeout == 0 disables the firmware watchdog (UEFI spec). */
typedef EFI_STATUS (*EFI_SET_WATCHDOG_TIMER)(UINTN, EFI_STATUS, UINTN,
                                             CHAR16 *);
/* LoadImage from a source buffer (FilePath == NULL) + StartImage: the
 * mechanism behind the serial `flash` hot-load debug aid. */
typedef EFI_STATUS (*EFI_LOAD_IMAGE)(BOOLEAN, EFI_HANDLE, void *, void *,
                                     UINTN, EFI_HANDLE *);
typedef EFI_STATUS (*EFI_START_IMAGE)(EFI_HANDLE, UINTN *, CHAR16 **);

typedef struct {
    EFI_TABLE_HEADER  Hdr;                 /* 0x00 */
    void             *RaiseTPL;            /* 0x18 */
    void             *RestoreTPL;          /* 0x20 */
    EFI_ALLOCATE_PAGES AllocatePages;      /* 0x28 */
    EFI_FREE_PAGES     FreePages;          /* 0x30 */
    EFI_GET_MEMORY_MAP GetMemoryMap;       /* 0x38 */
    EFI_ALLOCATE_POOL  AllocatePool;       /* 0x40 */
    EFI_FREE_POOL      FreePool;           /* 0x48 */
    EFI_CREATE_EVENT   CreateEvent;        /* 0x50 */
    EFI_SET_TIMER      SetTimer;           /* 0x58 */
    EFI_WAIT_FOR_EVENT WaitForEvent;       /* 0x60 */
    EFI_SIGNAL_EVENT   SignalEvent;        /* 0x68 */
    EFI_CLOSE_EVENT    CloseEvent;         /* 0x70 */
    EFI_CHECK_EVENT    CheckEvent;         /* 0x78 */
    void             *InstallProtocolInterface;   /* 0x80 */
    void             *ReinstallProtocolInterface;/* 0x88 */
    void             *UninstallProtocolInterface;/* 0x90 */
    EFI_HANDLE_PROTOCOL HandleProtocol;    /* 0x98 */
    /* Slots below are filled positionally up to LocateHandleBuffer. The
     * 0x138 offset is validated at runtime against OVMF (a spec-compliant
     * table) before the gfx backend relies on it. */
    void             *Reserved0xA0;              /* 0xA0 */
    void             *RegisterProtocolNotify;    /* 0xA8 */
    void             *LocateHandle;        /* 0xB0 */
    void             *LocateDevicePath;    /* 0xB8 */
    void             *InstallConfigurationTable; /* 0xC0 */
    EFI_LOAD_IMAGE     LoadImage;          /* 0xC8 */
    EFI_START_IMAGE    StartImage;         /* 0xD0 */
    void             *Exit;                /* 0xD8 */
    void             *UnloadImage;         /* 0xE0 */
    void             *ExitBootServices;    /* 0xE8 */
    void             *GetNextMonotonicCount;     /* 0xF0 */
    void             *Stall;               /* 0xF8 */
    EFI_SET_WATCHDOG_TIMER SetWatchdogTimer; /* 0x100 */
    void             *ConnectController;   /* 0x108 */
    void             *DisconnectController;/* 0x110 */
    void             *OpenProtocol;        /* 0x118 */
    void             *CloseProtocol;       /* 0x120 */
    void             *OpenProtocolInformation;   /* 0x128 */
    void             *ProtocolsPerHandle;  /* 0x130 */
    EFI_LOCATE_HANDLE_BUFFER LocateHandleBuffer; /* 0x138 */
} EFI_BOOT_SERVICES;

/* ------------------------------------------------------------------ */
/* Runtime services (ResetSystem used by the `reset` command)          */
/* ------------------------------------------------------------------ */
typedef EFI_STATUS (*EFI_RESET_SYSTEM)(UINTN, EFI_STATUS, UINTN, void *);

typedef struct {
    EFI_TABLE_HEADER Hdr;                  /* 0x00 */
    void *GetTime;                         /* 0x18 */
    void *SetTime;                         /* 0x20 */
    void *GetWakeupTime;                   /* 0x28 */
    void *SetWakeupTime;                   /* 0x30 */
    void *SetVirtualAddressMap;            /* 0x38 */
    void *ConvertPointer;                  /* 0x40 */
    void *GetVariable;                     /* 0x48 */
    void *GetNextVariableName;             /* 0x50 */
    void *SetVariable;                     /* 0x58 */
    void *GetNextHighMonotonicCount;       /* 0x60 */
    EFI_RESET_SYSTEM ResetSystem;          /* 0x68 */
} EFI_RUNTIME_SERVICES;

/* UEFI reset types */
#define EFI_RESET_FULL_SHUTDOWN  0
#define EFI_RESET_WARM           1
#define EFI_RESET_COLD           2
#define EFI_RESET_SHUTDOWN       3
#define EFI_RESET_PLATFORM_SPECIFIC 4

/* ------------------------------------------------------------------ */
/* System table                                                        */
/* ------------------------------------------------------------------ */
typedef struct {
    EFI_TABLE_HEADER  Hdr;                             /* 0x00 */
    CHAR16           *FirmwareVendor;                  /* 0x18 */
    UINT32            FirmwareRevision;                /* 0x20 */
    EFI_HANDLE        ConsoleInHandle;                 /* 0x28 */
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *ConIn;            /* 0x30 */
    EFI_HANDLE        ConsoleOutHandle;                /* 0x38 */
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *ConOut;           /* 0x40 */
    EFI_HANDLE        StdErrHandle;                    /* 0x48 */
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *StdErr;           /* 0x50 */
    EFI_RUNTIME_SERVICES *RuntimeServices;             /* 0x58 */
    EFI_BOOT_SERVICES    *BootServices;                /* 0x60 */
    UINTN               NumberOfTableEntries;          /* 0x68 */
    void               *ConfigurationTable;            /* 0x70 */
} EFI_SYSTEM_TABLE;

/* Globals set by efi_main */
extern EFI_SYSTEM_TABLE    *gST;
extern EFI_BOOT_SERVICES   *gBS;
extern EFI_RUNTIME_SERVICES *gRT;
extern EFI_HANDLE           gImageHandle;  /* our own image handle (for LoadImage) */

/* Small helpers implemented in uefi glue (main.c) */
UINTN velox_rdtsc(void);
