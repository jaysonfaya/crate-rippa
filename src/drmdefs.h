/* The few DRM/KMS and dma-buf structures JF VIZ uses, written out from the Linux UAPI (the build sysroot's kernel
 * headers are too old to have them). Layouts are the same on 32- and 64-bit. */
#pragma once
#include <stdint.h>
#include <sys/ioctl.h>

#define DRM_IOWR(nr, t) _IOWR('d', nr, t)
#define DRM_IOW(nr, t) _IOW('d', nr, t)

struct jdrm_modeinfo { uint32_t clock; uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
    uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan; uint32_t vrefresh, flags, type; char name[32]; };
struct jdrm_card_res { uint64_t fb_id_ptr, crtc_id_ptr, connector_id_ptr, encoder_id_ptr;
    uint32_t count_fbs, count_crtcs, count_connectors, count_encoders, min_width, max_width, min_height, max_height; };
struct jdrm_crtc { uint64_t set_connectors_ptr; uint32_t count_connectors, crtc_id, fb_id, x, y, gamma_size, mode_valid;
    struct jdrm_modeinfo mode; };
struct jdrm_fb_cmd2 { uint32_t fb_id, width, height, pixel_format, flags; uint32_t handles[4], pitches[4], offsets[4];
    uint64_t modifier[4]; };
struct jdrm_prime_handle { uint32_t handle, flags; int32_t fd; };
struct jdrm_gem_close { uint32_t handle, pad; };
struct jdrm_create_dumb { uint32_t height, width, bpp, flags, handle, pitch; uint64_t size; };
struct jdrm_map_dumb { uint32_t handle, pad; uint64_t offset; };
struct jdrm_destroy_dumb { uint32_t handle; };
struct jdrm_page_flip { uint32_t crtc_id, fb_id, flags, reserved; uint64_t user_data; };
struct jdrm_set_plane { uint32_t plane_id, crtc_id, fb_id, flags; int32_t crtc_x, crtc_y; uint32_t crtc_w, crtc_h;
    uint32_t src_x, src_y, src_h, src_w; };
struct jdrm_plane_res { uint64_t plane_id_ptr; uint32_t count_planes; };
struct jdrm_get_plane { uint32_t plane_id, crtc_id, fb_id, possible_crtcs, gamma_size, count_format_types; uint64_t format_type_ptr; };
struct jdrm_obj_props { uint64_t props_ptr, prop_values_ptr; uint32_t count_props, obj_id, obj_type; };
struct jdrm_get_prop { uint64_t values_ptr, enum_blob_ptr; uint32_t prop_id, flags; char name[32]; uint32_t count_values, count_enum_blobs; };
struct jdrm_atomic { uint32_t flags, count_objs; uint64_t objs_ptr, count_props_ptr, props_ptr, prop_values_ptr, reserved, user_data; };
struct jdrm_rmfb { uint32_t fb; };
struct jdma_sync { uint64_t flags; };

#define JDRM_GETRESOURCES DRM_IOWR(0xA0, struct jdrm_card_res)
#define JDRM_GETCRTC DRM_IOWR(0xA1, struct jdrm_crtc)
#define JDRM_SETCRTC DRM_IOWR(0xA2, struct jdrm_crtc)
#define JDRM_GETPROPERTY DRM_IOWR(0xAA, struct jdrm_get_prop)
#define JDRM_PAGE_FLIP DRM_IOWR(0xB0, struct jdrm_page_flip)
#define JDRM_CREATE_DUMB DRM_IOWR(0xB2, struct jdrm_create_dumb)
#define JDRM_MAP_DUMB DRM_IOWR(0xB3, struct jdrm_map_dumb)
#define JDRM_DESTROY_DUMB DRM_IOWR(0xB4, struct jdrm_destroy_dumb)
#define JDRM_GETPLANERESOURCES DRM_IOWR(0xB5, struct jdrm_plane_res)
#define JDRM_GETPLANE DRM_IOWR(0xB6, struct jdrm_get_plane)
#define JDRM_SETPLANE DRM_IOWR(0xB7, struct jdrm_set_plane)
#define JDRM_ADDFB2 DRM_IOWR(0xB8, struct jdrm_fb_cmd2)
#define JDRM_OBJ_GETPROPERTIES DRM_IOWR(0xB9, struct jdrm_obj_props)
#define JDRM_ATOMIC DRM_IOWR(0xBC, struct jdrm_atomic)
struct jdrm_obj_set_prop { uint64_t value; uint32_t prop_id, obj_id, obj_type; };
#define JDRM_OBJ_SETPROPERTY DRM_IOWR(0xBA, struct jdrm_obj_set_prop)
#define JDRM_GETFB2 DRM_IOWR(0xCE, struct jdrm_fb_cmd2)
#define JDRM_RMFB DRM_IOWR(0xAF, unsigned int)
#define JDRM_PRIME_HANDLE_TO_FD DRM_IOWR(0x2d, struct jdrm_prime_handle)
#define JDRM_GEM_CLOSE DRM_IOW(0x09, struct jdrm_gem_close)
#define JDMA_BUF_SYNC _IOW('b', 0, struct jdma_sync)

#define JDRM_FMT_XRGB8888 0x34325258u   /* 'XR24' */
#define JDRM_FMT_ARGB8888 0x34325241u   /* 'AR24' */
#define JDRM_OBJECT_PLANE 0xeeeeeeeeu
#define JDRM_CLOEXEC 02000000
#define JDRM_RDWR 2
