/*
 * efi.h - minimal hand-written UEFI definitions for the kern36 loader.
 * Only what the loader uses. Layouts follow the UEFI Specification 2.10; section numbers
 * are given per structure. Every firmware entry point uses the Microsoft x64 calling
 * convention (UEFI 2.10 s2.3.4), which is the default for the x86_64-windows target, but
 * EFIAPI makes it explicit so the header also compiles for other targets.
 */
#ifndef K36_EFI_H
#define K36_EFI_H

#include <stdint.h>
#include <stddef.h>

#define EFIAPI __attribute__((ms_abi))

typedef uint64_t UINTN;
typedef uint64_t EFI_STATUS;
typedef void    *EFI_HANDLE;
typedef void    *EFI_EVENT;
typedef uint16_t CHAR16; /* UCS-2; built with -fshort-wchar so L"" literals match */
typedef uint64_t EFI_PHYSICAL_ADDRESS;
typedef uint64_t EFI_VIRTUAL_ADDRESS;

#define EFI_ERROR_BIT        0x8000000000000000ULL
#define EFI_ERR(n)           (EFI_ERROR_BIT | (n))
#define EFI_ERROR(s)         (((s) & EFI_ERROR_BIT) != 0)
#define EFI_SUCCESS          0ULL
#define EFI_LOAD_ERROR       EFI_ERR(1)
#define EFI_INVALID_PARAMETER EFI_ERR(2)
#define EFI_UNSUPPORTED      EFI_ERR(3)
#define EFI_BAD_BUFFER_SIZE  EFI_ERR(4)
#define EFI_BUFFER_TOO_SMALL EFI_ERR(5)
#define EFI_NOT_READY        EFI_ERR(6)
#define EFI_DEVICE_ERROR     EFI_ERR(7)
#define EFI_OUT_OF_RESOURCES EFI_ERR(9)
#define EFI_VOLUME_CORRUPTED EFI_ERR(10)
#define EFI_NO_MEDIA         EFI_ERR(12)
#define EFI_NOT_FOUND        EFI_ERR(14)
#define EFI_ACCESS_DENIED    EFI_ERR(15)
#define EFI_ABORTED          EFI_ERR(21)
#define EFI_SECURITY_VIOLATION EFI_ERR(26)

typedef struct {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t  data4[8];
} EFI_GUID;

/* s4.2 */
typedef struct {
    uint64_t signature;
    uint32_t revision;
    uint32_t header_size;
    uint32_t crc32;
    uint32_t reserved;
} EFI_TABLE_HEADER;

/* ---- Simple Text Input / Output (s12.3, s12.4) ---- */
typedef struct {
    uint16_t scan_code;
    CHAR16   unicode_char;
} EFI_INPUT_KEY;

typedef struct EFI_SIMPLE_TEXT_INPUT_PROTOCOL EFI_SIMPLE_TEXT_INPUT_PROTOCOL;
struct EFI_SIMPLE_TEXT_INPUT_PROTOCOL {
    EFI_STATUS (EFIAPI *reset)(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *self, uint8_t extended);
    EFI_STATUS (EFIAPI *read_key_stroke)(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *self, EFI_INPUT_KEY *key);
    EFI_EVENT wait_for_key;
};

typedef struct {
    int32_t max_mode;
    int32_t mode;
    int32_t attribute;
    int32_t cursor_column;
    int32_t cursor_row;
    uint8_t cursor_visible;
} SIMPLE_TEXT_OUTPUT_MODE;

typedef struct EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL;
struct EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL {
    EFI_STATUS (EFIAPI *reset)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *self, uint8_t extended);
    EFI_STATUS (EFIAPI *output_string)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *self, const CHAR16 *s);
    EFI_STATUS (EFIAPI *test_string)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *self, const CHAR16 *s);
    EFI_STATUS (EFIAPI *query_mode)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *self, UINTN mode,
                                    UINTN *cols, UINTN *rows);
    EFI_STATUS (EFIAPI *set_mode)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *self, UINTN mode);
    EFI_STATUS (EFIAPI *set_attribute)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *self, UINTN attr);
    EFI_STATUS (EFIAPI *clear_screen)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *self);
    EFI_STATUS (EFIAPI *set_cursor_position)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *self, UINTN col,
                                             UINTN row);
    EFI_STATUS (EFIAPI *enable_cursor)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *self, uint8_t visible);
    SIMPLE_TEXT_OUTPUT_MODE *mode;
};

#define EFI_BLACK      0x00
#define EFI_LIGHTGRAY  0x07
#define EFI_LIGHTGREEN 0x0A
#define EFI_LIGHTRED   0x0C
#define EFI_YELLOW     0x0E
#define EFI_WHITE      0x0F

/* ---- Memory (s7.2) ---- */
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
    EfiUnacceptedMemoryType,
    EfiMaxMemoryType
} EFI_MEMORY_TYPE;

typedef enum {
    AllocateAnyPages,
    AllocateMaxAddress,
    AllocateAddress,
    MaxAllocateType
} EFI_ALLOCATE_TYPE;

/* Firmware may return descriptors LARGER than this struct (DescriptorSize); always step
 * through the map by the returned DescriptorSize, never by sizeof. */
typedef struct {
    uint32_t             type;
    uint32_t             pad;
    EFI_PHYSICAL_ADDRESS physical_start;
    EFI_VIRTUAL_ADDRESS  virtual_start;
    uint64_t             number_of_pages;
    uint64_t             attribute;
} EFI_MEMORY_DESCRIPTOR;

#define EFI_MEMORY_DESCRIPTOR_VERSION 1
#define EFI_MEMORY_UC      0x0000000000000001ULL
#define EFI_MEMORY_WB      0x0000000000000008ULL
#define EFI_MEMORY_SP      0x0000000000040000ULL /* "specific purpose" memory: not general RAM */
#define EFI_MEMORY_RUNTIME 0x8000000000000000ULL
#define EFI_PAGE_SIZE      4096ULL

/* ---- Boot services (s4.4) ---- */
typedef struct {
    EFI_TABLE_HEADER hdr;
    void *raise_tpl;
    void *restore_tpl;
    EFI_STATUS (EFIAPI *allocate_pages)(EFI_ALLOCATE_TYPE type, EFI_MEMORY_TYPE mem_type,
                                        UINTN pages, EFI_PHYSICAL_ADDRESS *memory);
    EFI_STATUS (EFIAPI *free_pages)(EFI_PHYSICAL_ADDRESS memory, UINTN pages);
    EFI_STATUS (EFIAPI *get_memory_map)(UINTN *map_size, EFI_MEMORY_DESCRIPTOR *map,
                                        UINTN *map_key, UINTN *desc_size, uint32_t *desc_version);
    EFI_STATUS (EFIAPI *allocate_pool)(EFI_MEMORY_TYPE type, UINTN size, void **buffer);
    EFI_STATUS (EFIAPI *free_pool)(void *buffer);
    void *create_event;
    void *set_timer;
    EFI_STATUS (EFIAPI *wait_for_event)(UINTN n, EFI_EVENT *events, UINTN *index);
    void *signal_event;
    void *close_event;
    void *check_event;
    void *install_protocol_interface;
    void *reinstall_protocol_interface;
    void *uninstall_protocol_interface;
    EFI_STATUS (EFIAPI *handle_protocol)(EFI_HANDLE handle, const EFI_GUID *protocol,
                                         void **interface);
    void *reserved;
    void *register_protocol_notify;
    void *locate_handle;
    void *locate_device_path;
    void *install_configuration_table;
    void *load_image;
    void *start_image;
    EFI_STATUS (EFIAPI *exit)(EFI_HANDLE image, EFI_STATUS status, UINTN data_size,
                              CHAR16 *data);
    void *unload_image;
    EFI_STATUS (EFIAPI *exit_boot_services)(EFI_HANDLE image, UINTN map_key);
    void *get_next_monotonic_count;
    EFI_STATUS (EFIAPI *stall)(UINTN microseconds);
    EFI_STATUS (EFIAPI *set_watchdog_timer)(UINTN timeout, uint64_t code, UINTN data_size,
                                            const CHAR16 *data);
    void *connect_controller;
    void *disconnect_controller;
    void *open_protocol;
    void *close_protocol;
    void *open_protocol_information;
    void *protocols_per_handle;
    void *locate_handle_buffer;
    EFI_STATUS (EFIAPI *locate_protocol)(const EFI_GUID *protocol, void *registration,
                                         void **interface);
    void *install_multiple_protocol_interfaces;
    void *uninstall_multiple_protocol_interfaces;
    void *calculate_crc32;
    void *copy_mem;
    void *set_mem;
    void *create_event_ex;
} EFI_BOOT_SERVICES;

/* ---- Configuration table (s4.6) ---- */
typedef struct {
    EFI_GUID vendor_guid;
    void    *vendor_table;
} EFI_CONFIGURATION_TABLE;

/* ---- System table (s4.3) ---- */
typedef struct {
    EFI_TABLE_HEADER                 hdr;
    CHAR16                          *firmware_vendor;
    uint32_t                         firmware_revision;
    EFI_HANDLE                       console_in_handle;
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *con_in;
    EFI_HANDLE                       console_out_handle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *con_out;
    EFI_HANDLE                       standard_error_handle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *std_err;
    void                            *runtime_services;
    EFI_BOOT_SERVICES               *boot_services;
    UINTN                            number_of_table_entries;
    EFI_CONFIGURATION_TABLE         *configuration_table;
} EFI_SYSTEM_TABLE;

/* ---- Loaded Image protocol (s9.1) ---- */
typedef struct {
    uint32_t          revision;
    EFI_HANDLE        parent_handle;
    EFI_SYSTEM_TABLE *system_table;
    EFI_HANDLE        device_handle;
    void             *file_path;
    void             *reserved;
    uint32_t          load_options_size;
    void             *load_options;
    void             *image_base;
    uint64_t          image_size;
    EFI_MEMORY_TYPE   image_code_type;
    EFI_MEMORY_TYPE   image_data_type;
    void             *unload;
} EFI_LOADED_IMAGE_PROTOCOL;

/* ---- File protocols (s13.4, s13.5) ---- */
typedef struct EFI_FILE_PROTOCOL EFI_FILE_PROTOCOL;
struct EFI_FILE_PROTOCOL {
    uint64_t revision;
    EFI_STATUS (EFIAPI *open)(EFI_FILE_PROTOCOL *self, EFI_FILE_PROTOCOL **new_handle,
                              const CHAR16 *name, uint64_t mode, uint64_t attributes);
    EFI_STATUS (EFIAPI *close)(EFI_FILE_PROTOCOL *self);
    void *delete_;
    EFI_STATUS (EFIAPI *read)(EFI_FILE_PROTOCOL *self, UINTN *size, void *buffer);
    void *write;
    void *get_position;
    EFI_STATUS (EFIAPI *set_position)(EFI_FILE_PROTOCOL *self, uint64_t position);
    EFI_STATUS (EFIAPI *get_info)(EFI_FILE_PROTOCOL *self, const EFI_GUID *type,
                                  UINTN *size, void *buffer);
    void *set_info;
    void *flush;
};

#define EFI_FILE_MODE_READ 0x0000000000000001ULL
#define EFI_FILE_DIRECTORY 0x0000000000000010ULL

typedef struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;
struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL {
    uint64_t revision;
    EFI_STATUS (EFIAPI *open_volume)(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *self,
                                     EFI_FILE_PROTOCOL **root);
};

typedef struct {
    uint16_t year;
    uint8_t  month, day, hour, minute, second, pad1;
    uint32_t nanosecond;
    int16_t  time_zone;
    uint8_t  daylight, pad2;
} EFI_TIME;

typedef struct {
    uint64_t size; /* of this struct including the variable-length file name */
    uint64_t file_size;
    uint64_t physical_size;
    EFI_TIME create_time;
    EFI_TIME last_access_time;
    EFI_TIME modification_time;
    uint64_t attribute;
    CHAR16   file_name[];
} EFI_FILE_INFO;

/* ---- Graphics Output Protocol (s12.9) ---- */
typedef enum {
    PixelRedGreenBlueReserved8BitPerColor, /* byte 0 = R */
    PixelBlueGreenRedReserved8BitPerColor, /* byte 0 = B */
    PixelBitMask,
    PixelBltOnly,                          /* no linear framebuffer */
    PixelFormatMax
} EFI_GRAPHICS_PIXEL_FORMAT;

typedef struct {
    uint32_t red_mask, green_mask, blue_mask, reserved_mask;
} EFI_PIXEL_BITMASK;

typedef struct {
    uint32_t                  version;
    uint32_t                  horizontal_resolution;
    uint32_t                  vertical_resolution;
    EFI_GRAPHICS_PIXEL_FORMAT pixel_format;
    EFI_PIXEL_BITMASK         pixel_information;
    uint32_t                  pixels_per_scan_line;
} EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;

typedef struct {
    uint32_t                              max_mode;
    uint32_t                              mode;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info;
    UINTN                                 size_of_info;
    EFI_PHYSICAL_ADDRESS                  frame_buffer_base;
    UINTN                                 frame_buffer_size;
} EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE;

typedef struct EFI_GRAPHICS_OUTPUT_PROTOCOL EFI_GRAPHICS_OUTPUT_PROTOCOL;
struct EFI_GRAPHICS_OUTPUT_PROTOCOL {
    EFI_STATUS (EFIAPI *query_mode)(EFI_GRAPHICS_OUTPUT_PROTOCOL *self, uint32_t mode,
                                    UINTN *size_of_info,
                                    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **info);
    EFI_STATUS (EFIAPI *set_mode)(EFI_GRAPHICS_OUTPUT_PROTOCOL *self, uint32_t mode);
    void *blt;
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *mode;
};

/* ---- GUIDs ---- */
#define EFI_LOADED_IMAGE_PROTOCOL_GUID \
    { 0x5b1b31a1, 0x9562, 0x11d2, { 0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }
#define EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID \
    { 0x964e5b22, 0x6459, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }
#define EFI_FILE_INFO_ID \
    { 0x09576e92, 0x6d3f, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }
#define EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID \
    { 0x9042a9de, 0x23dc, 0x4a38, { 0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a } }
#define EFI_ACPI_20_TABLE_GUID \
    { 0x8868e871, 0xe4f1, 0x11d3, { 0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81 } }
#define EFI_ACPI_10_TABLE_GUID \
    { 0xeb9d2d30, 0x2d88, 0x11d3, { 0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d } }
#define EFI_SMBIOS_TABLE_GUID \
    { 0xeb9d2d31, 0x2d88, 0x11d3, { 0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d } }
#define EFI_SMBIOS3_TABLE_GUID \
    { 0xf2fd1544, 0x9794, 0x4a2c, { 0x99, 0x2e, 0xe5, 0xbb, 0xcf, 0x20, 0xe3, 0x94 } }

#endif /* K36_EFI_H */
