/**
 * xrdp: A Remote Desktop Protocol server.
 *
 * Copyright (C) Jay Sorg 2020-2024
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#if defined(HAVE_CONFIG_H)
#include <config_ac.h>
#endif

#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "arch.h"
#include "parse.h"
#include "trans.h"
#include "os_calls.h"
#include "string_calls.h"
#include "log.h"

#include "xrdp_client_info.h"
#include "xrdp_accel_assist.h"
#include "xrdp_accel_assist_x11.h"
#include <X11/Xlib.h> /* Pixmap, in the EGL header's prototypes */
#include "xrdp_accel_assist_egl.h"

#if defined(HAVE_SYS_PRCTL_H)
#include <sys/prctl.h>
#include <signal.h>
#include <unistd.h>
#endif

#if defined(XRDP_VAAPI) || defined(XRDP_ACCEL_HEADLESS)
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <dirent.h>
#endif
#if defined(XRDP_ACCEL_HEADLESS)
#include <gbm.h>
#endif
#if defined(XRDP_VAAPI)
#include "xrdp_accel_assist_vaapi.h"
#include "xrdp_accel_assist_selftest.h"
#endif

#define ARRAYSIZE(x) (sizeof(x)/sizeof(*(x)))

#define GFX_MAP_SIZE_MIN 3145728

struct xorgxrdp_info
{
    struct trans *xorg_trans;
    struct trans *xrdp_trans;
    struct source_info si;
    int shmem_fd_ret;
    int shmem_bytes_ret;
    int idr_count;
    int pad0;
};

static int g_display_num = 0;
static int g_headless = 0; /* -w: frames arrive as dma-bufs, no X */
static int g_force_avc444 = -1; /* -1 = not yet checked, see XRDP_ACCEL_AVC444 */

/*****************************************************************************/
/* The shared buffer an encoded frame goes back to xrdp in: room for two views
   (AVC444) at the encoders' coded-buffer size each, width x height x 3/2 of
   the coded picture (up to 32 wide and 16 high aligned), plus their length
   fields, and never less than the old fixed 3 MiB. A fixed 3 MiB split in two
   was too small for a detailed 3840x2160 AVC444 frame, and the IDR that
   followed the failure was larger still. A memfd only takes the pages that
   are written, so the headroom costs nothing. */
static size_t
gfx_map_size(int width, int height)
{
    size_t w = ((size_t) (width > 0 ? width : 0) + 31) & ~(size_t) 31;
    size_t h = ((size_t) (height > 0 ? height : 0) + 15) & ~(size_t) 15;
    size_t bytes = 2 * (w * h * 3 / 2) + 64;

    return bytes > GFX_MAP_SIZE_MIN ? bytes : GFX_MAP_SIZE_MIN;
}

/*****************************************************************************/
static int
gfx_wiretosurface1(struct xorgxrdp_info *xi, struct stream *s)
{
    void *addr;
    int surface_id;
    int codec_id;
    int pixel_format;
    int flags;
    int num_rects_c;
    struct xh_rect *crects;
    int num_rects_d;
    int index;
    int left;
    int top;
    int width;
    int height;
    int cdata_bytes;
    size_t map_size;
    int rv;
    int encoder_flags;
    char *flags_pointer;
    char *final_pointer;
    char *codec_id_pointer;

    (void)pixel_format;
    (void)surface_id;
    (void)rv;

    /* xorgxrdp normally asks for the AVC444 codec id itself.
       XRDP_ACCEL_AVC444 forces the upgrade of AVC420 commands, for testing;
       only safe with a client that can decode 0x000E. */
    if (g_force_avc444 < 0)
    {
        const char *env = g_getenv("XRDP_ACCEL_AVC444");
        /* Tri-state as in xrdp_accel_assist_x11_avc444_enabled(); only
           force-on rewrites here. */
        g_force_avc444 = (env != NULL) && (g_strcmp(env, "0") != 0);
        if (g_force_avc444)
        {
            LOG(LOG_LEVEL_INFO, "gfx_wiretosurface1: XRDP_ACCEL_AVC444 is "
                "set, forcing AVC444 regardless of client capabilities");
        }
    }

    if (!s_check_rem(s, 11))
    {
        return 1;
    }
    in_uint16_le(s, surface_id);
    codec_id_pointer = s->p;
    in_uint16_le(s, codec_id);
    in_uint8(s, pixel_format);
    flags_pointer = s->p;
    in_uint32_le(s, flags);
    if (g_force_avc444 && codec_id == 0x000B) /* AVC420 -> AVC444 */
    {
        codec_id = 0x000E;
    }
    /* The codec id follows the monitor's aux layout: 0x000E v1, 0x000F v2.
       Either may arrive: xorgxrdp asks for 0x000E, wlxrdp for what the
       client offers. */
    if (codec_id == 0x000E || codec_id == 0x000F)
    {
        codec_id = xrdp_accel_assist_x11_mon_avc444_v2(surface_id)
                   ? 0x000F : 0x000E;
    }
    LOG_DEVEL(LOG_LEVEL_INFO, "gfx_wiretosurface1: surface_id %d codec_id %d "
              "pixel_format %d flags %d",
              surface_id, codec_id, pixel_format, flags);
    in_uint16_le(s, num_rects_d);
    if ((num_rects_d < 1) || (num_rects_d > 16 * 1024) ||
            (!s_check_rem(s, num_rects_d * 8)))
    {
        return 1;
    }
    in_uint8s(s, num_rects_d * 8);
    if (!s_check_rem(s, 2))
    {
        return 1;
    }

    in_uint16_le(s, num_rects_c);
    if ((num_rects_c < 1) || (num_rects_c > 16 * 1024) ||
            (!s_check_rem(s, num_rects_c * 8)))
    {
        return 1;
    }
    crects = g_new0(struct xh_rect, num_rects_c);
    if (crects == NULL)
    {
        return 1;
    }
    for (index = 0; index < num_rects_c; index++)
    {
        in_uint16_le(s, crects[index].x);
        in_uint16_le(s, crects[index].y);
        in_uint16_le(s, crects[index].w);
        in_uint16_le(s, crects[index].h);
    }
    if (!s_check_rem(s, 8))
    {
        g_free(crects);
        return 1;
    }
    in_uint16_le(s, left);
    in_uint16_le(s, top);
    in_uint16_le(s, width);
    in_uint16_le(s, height);
    final_pointer = s->p;

    (void)left;
    (void)top;

    if (xi->shmem_fd_ret != -1)
    {
        LOG(LOG_LEVEL_ERROR, "gfx_wiretosurface1: xi->shmem_fd_ret "
            "should be -1, it is %d", xi->shmem_fd_ret);
    }
    map_size = gfx_map_size(width, height);
    if (g_alloc_shm_map_fd(&addr, &(xi->shmem_fd_ret), map_size) != 0)
    {
        g_free(crects);
        return 1;
    }
    LOG_DEVEL(LOG_LEVEL_INFO, "gfx_wiretosurface1: addr %p fd %d size %u",
              addr, xi->shmem_fd_ret, (unsigned int) map_size);

    cdata_bytes = (int) map_size;
    /* Keep xorgxrdp's flag bits rather than rebuilding the word, so a bit
       added later is not silently cleared. */
    encoder_flags = flags & ~(unsigned int) (XH_ENC_FLAGS_FORCEIDR |
                    XH_ENC_FLAGS_AUXVIEW);
    if (xi->idr_count > 0)
    {
        encoder_flags |= XH_ENC_FLAGS_FORCEIDR;
        xi->idr_count--;
    }
    rv = xrdp_accel_assist_x11_encode_pixmap(0, 0,
         width, height, surface_id,
         num_rects_c, crects,
         addr, &cdata_bytes,
         codec_id, encoder_flags);
    LOG_DEVEL(LOG_LEVEL_INFO, "gfx_wiretosurface1: rv %d cdata_bytes %d",
              rv, cdata_bytes);
    if (rv == ENCODER_ERROR || rv == FRAME_UNCHANGED)
    {
        /* Nothing encoded: forward the frame empty, not the whole shared
           buffer as if it held a picture. xrdp skips an empty pre-encoded
           frame. After an error the next frame is an IDR; after
           FRAME_UNCHANGED (only repainted pixels) nothing was owed. */
        cdata_bytes = 0;
    }
    if (codec_id == 0x000E || codec_id == 0x000F)
    {
        int alen1 = ((unsigned char *) addr)[0]
                    | (((unsigned char *) addr)[1] << 8)
                    | (((unsigned char *) addr)[2] << 16)
                    | (((unsigned char *) addr)[3] << 24);
        LOG(LOG_LEVEL_DEBUG, "gfx_wiretosurface1: AVC444 codec_id 0x%4.4x "
            "rv %d cdata_bytes %d (len1 %d)", codec_id, rv, cdata_bytes, alen1);
    }

    s->p = codec_id_pointer;
    out_uint16_le(s, codec_id); /* forward the (possibly forced) codec id */
    s->p = flags_pointer;
    flags |= 1;
    out_uint32_le(s, flags); /* set already encoded bit */
    s->p = final_pointer;

    xi->shmem_bytes_ret = cdata_bytes;

    g_free(crects);
    g_munmap(addr, map_size);
    if (cdata_bytes == 0)
    {
        /* the frame's end says no shared memory: send no fd either, or its
           payload lands in xrdp's message stream */
        g_file_close(xi->shmem_fd_ret);
        xi->shmem_fd_ret = -1;
    }
    /* otherwise do not close xi->shmem_fd_ret here, it will get closed
       after sent */

    return 0;
}

/*****************************************************************************/
static int
xorg_process_message_62(struct xorgxrdp_info *xi, struct stream *s)
{
    int recv_bytes;
    int total_cmd_bytes;
    int total_shm_bytes;
    int cmd_bytes;
    int cmd_id;
    int fd;
    unsigned int num_fds;
    char msg[4];
    char *total_holdp;
    char *total_holdend;
    char *holdp;
    char *holdend;

    if (!s_check_rem(s, 4))
    {
        return 1;
    }
    in_uint32_le(s, total_cmd_bytes);
    LOG_DEVEL(LOG_LEVEL_INFO, "xorg_process_message_62: "
              "total_cmd_bytes %d",
              total_cmd_bytes);
    if ((total_cmd_bytes < 1) || (total_cmd_bytes > 32 * 1024) ||
            (!s_check_rem(s, total_cmd_bytes)))
    {
        return 1;
    }
    total_holdp = s->p;
    total_holdend = s->end;
    s->end = s->p + total_cmd_bytes;
    LOG_DEVEL(LOG_LEVEL_INFO, "xorg_process_message_62: "
              "rem %d",
              (int)(s->end - s->p));
    while (s_check_rem(s, 8))
    {
        holdp = s->p;
        in_uint16_le(s, cmd_id);
        in_uint8s(s, 2); /* flags */
        in_uint32_le(s, cmd_bytes);
        LOG_DEVEL(LOG_LEVEL_INFO, "xorg_process_message_62: "
                  "cmd_id %d cmd_bytes %d",
                  cmd_id, cmd_bytes);
        if ((cmd_bytes < 8) || (cmd_bytes > 32 * 1024) ||
                (!s_check_rem(s, cmd_bytes - 8)))
        {
            return 1;
        }
        holdend = s->end;
        s->end = holdp + cmd_bytes;
        switch (cmd_id)
        {
            case 0x0001: /* XR_RDPGFX_CMDID_WIRETOSURFACE_1 */
                if (gfx_wiretosurface1(xi, s) != 0)
                {
                    return 1;
                }
                break;
            case 0x000E: /* XR_RDPGFX_CMDID_RESETGRAPHICS */
                LOG(LOG_LEVEL_INFO, "xorg_process_message_62: "
                    "XR_RDPGFX_CMDID_RESETGRAPHICS detected");
                break;
        }
        /* setup for next cmd */
        s->p = holdp + cmd_bytes;
        s->end = holdend;
        LOG_DEVEL(LOG_LEVEL_INFO, "xorg_process_message_62: "
                  "rem %d",
                  (int)(s->end - s->p));
    }
    s->p = total_holdp + total_cmd_bytes;
    s->end = total_holdend;
    if (!s_check_rem(s, 4))
    {
        return 1;
    }
    in_uint32_le(s, total_shm_bytes);
    s->p -= 4;
    out_uint32_le(s, xi->shmem_bytes_ret);
    LOG_DEVEL(LOG_LEVEL_INFO, "xorg_process_message_62: "
              "total_shm_bytes %d",
              total_shm_bytes);
    if (total_shm_bytes < 1)
    {
        /* return no error */
        return 0;
    }
    num_fds = 0;
    if (g_tcp_can_recv(xi->xorg_trans->sck, 5000) == 0)
    {
        return 1;
    }
    recv_bytes = g_sck_recv_fd_set(xi->xorg_trans->sck, msg, 4,
                                   &fd, 1, &num_fds);
    LOG_DEVEL(LOG_LEVEL_INFO, "xorg_process_message_62: "
              "g_sck_recv_fd_set rv %d fd %d, num_fds %d",
              recv_bytes, fd, num_fds);
    if (recv_bytes == 4)
    {
        if (num_fds == 1)
        {
            g_file_close(fd);
            /* return no error */
            return 0;
        }
    }
    return 1;
}

/*****************************************************************************/
static int
xorg_process_message_63(struct xorgxrdp_info *xi, struct stream *s)
{
    int recv_bytes;
    unsigned int num_fds;
    char msg[4];

    if (xi->shmem_fd_ret != -1)
    {
        LOG(LOG_LEVEL_ERROR, "xorg_process_message_63: xi->shmem_fd_ret "
            "should be -1, it is %d", xi->shmem_fd_ret);
    }
    num_fds = -1;
    if (g_tcp_can_recv(xi->xorg_trans->sck, 5000) == 0)
    {
        return 1;
    }
    recv_bytes = g_sck_recv_fd_set(xi->xorg_trans->sck, msg, 4,
                                   &(xi->shmem_fd_ret), 1, &num_fds);
    LOG_DEVEL(LOG_LEVEL_INFO, "xorg_process_message_63: "
              "g_sck_recv_fd_set rv %d fd %d, num_fds %d",
              recv_bytes, xi->shmem_fd_ret, num_fds);
    if (recv_bytes == 4)
    {
        if (num_fds == 1)
        {
            return 0;
        }
    }
    return 1;
}

/*****************************************************************************/
static int
xorg_process_message_64(struct xorgxrdp_info *xi, struct stream *s)
{
    int num_drects;
    int num_crects;
    int flags;
    int shmem_bytes;
    int shmem_offset;
    int frame_id;
    int left;
    int top;
    int width;
    int height;
    int twidth;
    int theight;
    int cdata_bytes;
    int index;
    int recv_bytes;
    int encoder_flags;
    enum encoder_result rv;
    struct xh_rect *crects;
    char *bmpdata;
    char msg[4];
    unsigned int num_fds;
    void *shmem_ptr;

    (void)twidth;
    (void)theight;
    (void)frame_id;

    /* dirty pixels */
    in_uint16_le(s, num_drects);
    in_uint8s(s, 8 * num_drects);
    /* copied pixels */
    in_uint16_le(s, num_crects);
    crects = g_new(struct xh_rect, num_crects);
    for (index = 0; index < num_crects; index++)
    {
        in_uint16_le(s, crects[index].x);
        in_uint16_le(s, crects[index].y);
        in_uint16_le(s, crects[index].w);
        in_uint16_le(s, crects[index].h);
    }
    char *flag_pointer = s->p;
    in_uint32_le(s, flags);
    LOG_DEVEL(LOG_LEVEL_INFO, "xorg_process_message_64: flags 0x%8.8X", flags);
    in_uint32_le(s, frame_id);
    in_uint32_le(s, shmem_bytes);
    in_uint32_le(s, shmem_offset);

    in_uint16_le(s, left);
    in_uint16_le(s, top);
    in_uint16_le(s, width);
    in_uint16_le(s, height);
    in_uint16_le(s, twidth);
    in_uint16_le(s, theight);
    char *final_pointer = s->p;

    if (xi->shmem_fd_ret != -1)
    {
        LOG(LOG_LEVEL_ERROR, "xorg_process_message_64: xi->shmem_fd_ret "
            "should be -1, it is %d", xi->shmem_fd_ret);
    }

    num_fds = -1;
    if (g_tcp_can_recv(xi->xorg_trans->sck, 5000) == 0)
    {
        g_free(crects);
        return 1;
    }
    recv_bytes = g_sck_recv_fd_set(xi->xorg_trans->sck, msg, 4,
                                   &(xi->shmem_fd_ret), 1, &num_fds);
    LOG_DEVEL(LOG_LEVEL_INFO, "xorg_process_message_64: "
              "g_sck_recv_fd_set rv %d fd %d, num_fds %d",
              recv_bytes, xi->shmem_fd_ret, num_fds);

    shmem_ptr = NULL;
    if (recv_bytes == 4)
    {
        if (num_fds == 1)
        {
            if (g_file_map(xi->shmem_fd_ret, 1, 1, shmem_bytes,
                           &shmem_ptr) == 0)
            {
                bmpdata = (char *)shmem_ptr;
                bmpdata += shmem_offset;

                /* The encoder writes behind a 4-byte length, into what is
                   left of xorgxrdp's mapping after shmem_offset: no more */
                if ((shmem_offset < 0) || (shmem_offset > shmem_bytes - 5))
                {
                    LOG(LOG_LEVEL_ERROR, "xorg_process_message_64: offset %d "
                        "leaves no room in %d bytes", shmem_offset,
                        shmem_bytes);
                }
                else if ((bmpdata != NULL) && (flags & 1))
                {
                    cdata_bytes = shmem_bytes - shmem_offset - 4;
                    encoder_flags = 0;
                    if (xi->idr_count > 0)
                    {
                        encoder_flags = XH_ENC_FLAGS_FORCEIDR;
                        xi->idr_count--;
                    }
                    rv = xrdp_accel_assist_x11_encode_pixmap(left, top,
                         width, height,
                         (flags >> 28) & 0xF,
                         num_crects, crects,
                         bmpdata + 4,
                         &cdata_bytes, 0x000B /* AVC420 */, encoder_flags);
                    if (rv == ENCODER_ERROR)
                    {
                        LOG(LOG_LEVEL_ERROR, "error %d", rv);
                    }
                    if (rv == KEY_FRAME_ENCODED)
                    {
                        s->p = flag_pointer;
                        out_uint32_le(s, flags | 1 | 2);
                        s->p = final_pointer;
                    }

                    bmpdata[0] = cdata_bytes;
                    bmpdata[1] = cdata_bytes >> 8;
                    bmpdata[2] = cdata_bytes >> 16;
                    bmpdata[3] = cdata_bytes >> 24;
                    LOG_DEVEL(LOG_LEVEL_INFO, "cdata_bytes %d", cdata_bytes);
                }
            }
        }
        else
        {
            LOG(LOG_LEVEL_INFO,
                "xorg_process_message_64: num_fds %d", num_fds);
        }
    }
    else
    {
        LOG(LOG_LEVEL_INFO,
            "xorg_process_message_64: recv_bytes %d", recv_bytes);
    }

    if (shmem_ptr != NULL)
    {
        g_munmap(shmem_ptr, shmem_bytes);
    }
    g_free(crects);
    return 0;
}

/*****************************************************************************/
/* XH_BATCH_DMABUF_BUFFER: import one capture buffer; its fd follows the
   batch on the socket. */
static int
xorg_process_dmabuf_buffer(struct xorgxrdp_info *xi, struct stream *s)
{
    int width;
    int height;
    int mon_id;
    int buf;
    unsigned int fourcc;
    unsigned int stride;
    unsigned int offset;
    unsigned int mod_lo;
    unsigned int mod_hi;
    unsigned int num_fds;
    int fd;
    char msg[4];
    inf_image_t image;
    int rv;

    if (!g_headless || !s_check_rem(s, XH_BATCH_DMABUF_BUFFER_BYTES - 4))
    {
        return 1;
    }
    in_uint16_le(s, width);
    in_uint16_le(s, height);
    in_uint32_le(s, mon_id);
    in_uint32_le(s, buf);
    in_uint32_le(s, fourcc);
    in_uint32_le(s, stride);
    in_uint32_le(s, offset);
    in_uint32_le(s, mod_lo);
    in_uint32_le(s, mod_hi);

    fd = -1;
    num_fds = 0;
    if (g_tcp_can_recv(xi->xorg_trans->sck, 5000) == 0 ||
            g_sck_recv_fd_set(xi->xorg_trans->sck, msg, 4, &fd, 1,
                              &num_fds) != 4 || num_fds != 1)
    {
        LOG(LOG_LEVEL_ERROR, "dma-buf buffer: no fd");
        return 1;
    }
    LOG(LOG_LEVEL_INFO, "dma-buf buffer: mon %d buf %d %dx%d fourcc 0x%8.8x "
        "stride %u modifier 0x%8.8x%8.8x", mon_id, buf, width, height,
        fourcc, stride, mod_hi, mod_lo);
    rv = 0;
    if (buf == 0)
    {
        rv = xrdp_accel_assist_x11_create_surface(width, height, mon_id);
    }
    if (rv == 0)
    {
        rv = xrdp_accel_assist_inf_egl_import_dmabuf(
                 width, height, fourcc, fd, offset, stride,
                 ((unsigned long long) mod_hi << 32) | mod_lo, &image);
    }
    if (rv == 0)
    {
        rv = xrdp_accel_assist_x11_set_source_image(mon_id, buf, image);
    }
    /* the EGLImage holds the buffer; the fd is no longer needed */
    g_file_close(fd);
    return rv;
}

/*****************************************************************************/
/* data going from xorg to xrdp */
static int
xorg_process_message(struct xorgxrdp_info *xi, struct stream *s)
{
    int type;
    int num;
    int size;
    int index;
    char *phold;
    char *endhold;
    int width;
    int height;
    int magic;
    int con_id;
    int mon_id;
    int caps;
    int ret;

    xi->shmem_fd_ret = -1;
    in_uint16_le(s, type);
    in_uint16_le(s, num);
    in_uint32_le(s, size);
    if (type == 3)
    {
        for (index = 0; index < num; index++)
        {
            phold = s->p;
            in_uint16_le(s, type);
            in_uint16_le(s, size);
            endhold = s->end;
            s->end = phold + size;
            switch (type)
            {
                case 62:
                    /* process_server_egfx_shmfd */
                    if (xorg_process_message_62(xi, s) != 0)
                    {
                        LOG(LOG_LEVEL_ERROR, "xorg_process_message: "
                            "xorg_process_message_62 failed");
                        return 1;
                    }
                    break;
                case 63:
                    /* process_server_set_pointer_shmfd */
                    if (xorg_process_message_63(xi, s) != 0)
                    {
                        LOG(LOG_LEVEL_ERROR, "xorg_process_message: "
                            "xorg_process_message_63 failed");
                        return 1;
                    }
                    break;
                case 64:
                    /* process_server_paint_rect_shmfd */
                    if (xorg_process_message_64(xi, s) != 0)
                    {
                        LOG(LOG_LEVEL_ERROR, "xorg_process_message: "
                            "xorg_process_message_64 failed");
                        return 1;
                    }
                    break;
            }
            s->p = phold + size;
            s->end = endhold;
        }
    }
    else if (type == 100)
    {
        for (index = 0; index < num; index++)
        {
            phold = s->p;
            in_uint16_le(s, type);
            in_uint16_le(s, size);
            LOG(LOG_LEVEL_DEBUG, "100 type %d size %d", type, size);
            switch (type)
            {
                case 1:
                    LOG(LOG_LEVEL_DEBUG, "calling xrdp_accel_assist_x11_delete_all_pixmaps");
                    xrdp_accel_assist_x11_delete_all_pixmaps();
                    break;
                case 2:
                    in_uint16_le(s, width);
                    in_uint16_le(s, height);
                    in_uint32_le(s, magic);
                    in_uint32_le(s, con_id);
                    in_uint32_le(s, mon_id);
                    LOG(LOG_LEVEL_DEBUG, "calling xrdp_accel_assist_x11_create_pixmap");
                    xrdp_accel_assist_x11_create_pixmap(width, height, magic,
                                                        con_id, mon_id);
                    break;
                case XH_BATCH_DMABUF_BUFFER:
                    if (xorg_process_dmabuf_buffer(xi, s) != 0)
                    {
                        LOG(LOG_LEVEL_ERROR, "xorg_process_message: "
                            "dma-buf buffer failed");
                    }
                    break;
                case 4:
                    /* Session capabilities, sent by xorgxrdp before the
                       pixmap creates that depend on them. Either side may be
                       older: unknown messages are skipped by size. Ids are
                       shared with xrdp, which parses the same batch; 3 is
                       taken there. */
                    in_uint32_le(s, caps);
                    LOG(LOG_LEVEL_INFO, "session capabilities 0x%8.8x", caps);
                    xrdp_accel_assist_x11_set_caps(caps);
                    break;
            }
            s->p = phold + size;
        }
        /* this will force I frames for 10 frames */
        xi->idr_count = 10;
        LOG(LOG_LEVEL_INFO, "setting idr_count to %d", xi->idr_count);
    }
    s->p = s->data;
    if (xi->shmem_fd_ret == -1)
    {
        /* no shared memory, ok */
        ret = trans_write_copy_s(xi->xrdp_trans, s);
        return ret;
    }
    /* using posix shared memory, got to pass fd on to xrdp */
    ret = trans_force_write_s(xi->xrdp_trans, s);
    if (ret)
    {
        return ret;
    }
    ret = g_sck_send_fd_set(xi->xrdp_trans->sck, "int", 4,
                            &(xi->shmem_fd_ret), 1);
    if (ret < 0)
    {
        return 1;
    }
    g_file_close(xi->shmem_fd_ret);
    return 0;
}

/*****************************************************************************/
static int
xorg_data_in(struct trans *trans)
{
    struct stream *s;
    int len;
    struct xorgxrdp_info *xi;

    xi = (struct xorgxrdp_info *) (trans->callback_data);
    s = trans_get_in_s(trans);
    switch (trans->extra_flags)
    {
        case 1:
            s->p = s->data;
            in_uint8s(s, 4);
            in_uint32_le(s, len);
            if ((len < 0) || (len > 128 * 1024))
            {
                LOG(LOG_LEVEL_ERROR, "bad size %d", len);
                return 1;
            }
            if (len > 0)
            {
                trans->header_size = len + 8;
                trans->extra_flags = 2;
                break;
            }
        /* fall through */
        case 2:
            s->p = s->data;
            if (xorg_process_message(xi, s) != 0)
            {
                LOG(LOG_LEVEL_ERROR, "xorg_process_message failed");
                return 1;
            }
            init_stream(s, 0);
            trans->header_size = 8;
            trans->extra_flags = 1;
            break;
    }
    return 0;
}

/*****************************************************************************/
/* data going from xrdp to xorg
 *
 * On entry, at least 6 octets are guaranteed to be in the stream */
static int
xrdp_process_message(struct xorgxrdp_info *xi, struct stream *s)
{
    int len;
    int msg_type1;
    int msg_type2;

    in_uint32_le(s, len);
    in_uint16_le(s, msg_type1);
    if (msg_type1 == 103) /* client message */
    {
        // Short messages are not our problem - fail safely
        if (s_check_rem(s, 4))
        {
            in_uint32_le(s, msg_type2);
            if (msg_type2 == 200) /* invalidate */
            {
                LOG(LOG_LEVEL_DEBUG,
                    "Invalidate found (len: %d, msg1: %d, msg2: %d)",
                    len, msg_type1, msg_type2);
            }
            else if (msg_type2 == 300) /* resize */
            {
                LOG(LOG_LEVEL_DEBUG,
                    "Resize 300 found (len: %d, msg1: %d, msg2: %d)",
                    len, msg_type1, msg_type2);
            }
            else if (msg_type2 == 302) /* resize */
            {
                LOG(LOG_LEVEL_DEBUG,
                    "Resize 302 found (len: %d, msg1: %d, msg2: %d)",
                    len, msg_type1, msg_type2);
            }
        }
    }
    else if (msg_type1 == 106 && s_check_rem(s, 12)) /* client region ex */
    {
        int flags;
        int ack;
        int rtt;

        /* a frame ack; newer xrdp appends its send-to-ack round trip */
        in_uint32_le(s, flags);
        in_uint32_le(s, ack);
        in_uint32_le(s, rtt);
        (void)flags;
        (void)ack;
        xrdp_accel_assist_x11_note_rtt(rtt);
    }
    /* Reset read pointer */
    s->p = s->data;
    return trans_write_copy_s(xi->xorg_trans, s);
}

/*****************************************************************************/
static int
xrdp_data_in(struct trans *trans)
{
    struct stream *s;
    int len;
    struct xorgxrdp_info *xi;

    xi = (struct xorgxrdp_info *) (trans->callback_data);
    s = trans_get_in_s(trans);
    switch (trans->extra_flags)
    {
        case 1:
            s->p = s->data;
            in_uint32_le(s, len);
            if ((len <= 6) || (len > 128 * 1024))
            {
                LOG(LOG_LEVEL_ERROR, "bad size %d", len);
                return 1;
            }
            trans->header_size = len;
            trans->extra_flags = 2;
            break;

        case 2:
            s->p = s->data;
            if (xrdp_process_message(xi, s) != 0)
            {
                LOG(LOG_LEVEL_ERROR, "xrdp_process_message failed");
                return 1;
            }
            init_stream(s, 0);
            trans->header_size = 4;
            trans->extra_flags = 1;
            break;
    }
    return 0;
}

/*****************************************************************************/
static void
sigpipe_func(int sig)
{
    (void) sig;
}

/*****************************************************************************/
static int
get_log_path(char *path, int bytes)
{
    char *log_path;
    int rv;

    rv = 1;
    log_path = g_getenv("XRDP_ACCEL_ASSIST_LOG_PATH");
    if (log_path == 0)
    {
        log_path = g_getenv("XDG_DATA_HOME");
        if (log_path != 0)
        {
            g_snprintf(path, bytes, "%s%s", log_path, "/xrdp");
            if (g_directory_exist(path) || (g_mkdir(path) == 0))
            {
                rv = 0;
            }
        }
    }
    else
    {
        g_snprintf(path, bytes, "%s", log_path);
        if (g_directory_exist(path) || (g_mkdir(path) == 0))
        {
            rv = 0;
        }
    }
    if (rv != 0)
    {
        log_path = g_getenv("HOME");
        if (log_path != 0)
        {
            g_snprintf(path, bytes, "%s%s", log_path, "/.local");
            if (g_directory_exist(path) || (g_mkdir(path) == 0))
            {
                g_snprintf(path, bytes, "%s%s", log_path, "/.local/share");
                if (g_directory_exist(path) || (g_mkdir(path) == 0))
                {
                    g_snprintf(path, bytes, "%s%s", log_path, "/.local/share/xrdp");
                    if (g_directory_exist(path) || (g_mkdir(path) == 0))
                    {
                        rv = 0;
                    }
                }
            }
        }
    }
    return rv;
}

/*****************************************************************************/
static enum logLevels
get_log_level(const char *level_str, enum logLevels default_level)
{
    static const char *levels[] = {
        "LOG_LEVEL_ALWAYS",
        "LOG_LEVEL_ERROR",
        "LOG_LEVEL_WARNING",
        "LOG_LEVEL_INFO",
        "LOG_LEVEL_DEBUG",
        "LOG_LEVEL_TRACE"
    };
    unsigned int i;

    if (level_str == NULL || level_str[0] == 0)
    {
        return default_level;
    }
    for (i = 0; i < ARRAYSIZE(levels); ++i)
    {
        if (g_strcasecmp(levels[i], level_str) == 0)
        {
            return (enum logLevels) i;
        }
    }
    return default_level;
}

/*****************************************************************************/
static int
get_display_num_from_display(char *display_text)
{
    int index;
    int mode;
    int host_index;
    int disp_index;
    int scre_index;
    char host[256];
    char disp[256];
    char scre[256];

    g_memset(host, 0, 256);
    g_memset(disp, 0, 256);
    g_memset(scre, 0, 256);

    index = 0;
    host_index = 0;
    disp_index = 0;
    scre_index = 0;
    mode = 0;

    while (display_text[index] != 0)
    {
        if (display_text[index] == ':')
        {
            mode = 1;
        }
        else if (display_text[index] == '.')
        {
            mode = 2;
        }
        else if (mode == 0)
        {
            host[host_index] = display_text[index];
            host_index++;
        }
        else if (mode == 1)
        {
            disp[disp_index] = display_text[index];
            disp_index++;
        }
        else if (mode == 2)
        {
            scre[scre_index] = display_text[index];
            scre_index++;
        }

        index++;
    }

    host[host_index] = 0;
    disp[disp_index] = 0;
    scre[scre_index] = 0;
    g_display_num = g_atoi(disp);
    return 0;
}

/*****************************************************************************/
static int
xrdp_accel_assist_setup_log(void)
{
    struct log_config logconfig;
    enum logLevels log_level;
    char log_path[256];
    char log_file[256];
    char *display_text;
    int error;

    if (get_log_path(log_path, 255) != 0)
    {
        g_writeln("error reading XRDP_ACCEL_ASSIST_LOG_PATH and HOME "
                  "environment variable");
        g_deinit();
        return 1;
    }
    display_text = g_getenv("DISPLAY");
    if (display_text != NULL)
    {
        get_display_num_from_display(display_text);
    }
    g_snprintf(log_file, 255, "%s/xrdp-accel-assist.%d.log", log_path,
               g_display_num);
    g_writeln("xrdp-accel-assist::xrdp_accel_assist_setup_log: using "
              "log file [%s]", log_file);
    if (g_file_exist(log_file))
    {
        g_file_delete(log_file);
    }
    log_level = get_log_level(g_getenv("XRDP_ACCEL_ASSIST_LOG_LEVEL"),
                              LOG_LEVEL_INFO);
    logconfig.log_file = log_file;
    logconfig.fd = -1;
    logconfig.log_level = log_level;
    logconfig.enable_syslog = 0;
    logconfig.syslog_level = LOG_LEVEL_ALWAYS;
    logconfig.program_name = "xrdp_accel_assist";
    logconfig.enable_console = 0;
    logconfig.enable_pid = 1;
#ifdef LOG_PER_LOGGER_LEVEL
    logconfig.per_logger_level = NULL;
#endif
    error = log_start_from_param(&logconfig);

    return error;
}

/*****************************************************************************/
/* The backend waits for this before it hands us the xrdp connection: a
   helper whose encoder cannot start exits without writing it, and the
   backend carries on without accel-assist (software encoding) instead of
   losing the client with us */
static void
signal_ready(void)
{
    int ready_fd;

    if (g_getenv("XRDP_ACCEL_ASSIST_READY_FD") == NULL)
    {
        return;
    }
    ready_fd = g_atoi(g_getenv("XRDP_ACCEL_ASSIST_READY_FD"));
    if (ready_fd > 2)
    {
        if (g_file_write(ready_fd, "R", 1) != 1)
        {
            LOG(LOG_LEVEL_WARNING, "could not signal readiness");
        }
        g_file_close(ready_fd);
    }
}

#if defined(XRDP_VAAPI) || defined(XRDP_ACCEL_HEADLESS)
/*****************************************************************************/
/* The render node to encode on. XRDP_VAAPI_DEVICE names it outright.
   Otherwise it is the render node of the GPU the session renders on, passed
   as XRDP_ACCEL_ASSIST_DRM_DEVICE by xorgxrdp (the node glamor opened, card
   or render) or wlxrdp (the compositor's main device): the frames reach the
   encoder as dma-bufs, so both must be on one GPU. Without either (an
   older xorgxrdp or wlxrdp), /dev/dri/renderD128, which is also glamor's
   default. Headless (Wayland), GL renders on this node too.
   XRDP_VAAPI_DEVICE names it for NVENC as well: the variable predates NVENC
   support here. */
const char *
xrdp_accel_assist_render_node(void)
{
    static char node[64];
    static int resolved = 0;
    const char *dev;
    char path[128];
    struct stat st;
    DIR *dir;
    struct dirent *ent;
    int found;

    dev = g_getenv("XRDP_VAAPI_DEVICE");
    if (dev != NULL)
    {
        return dev;
    }
    if (resolved)
    {
        return node;
    }
    resolved = 1;
    g_strncpy(node, "/dev/dri/renderD128", sizeof(node) - 1);
    dev = g_getenv("XRDP_ACCEL_ASSIST_DRM_DEVICE");
    if (dev == NULL)
    {
        return node;
    }
    if (stat(dev, &st) != 0 || !S_ISCHR(st.st_mode))
    {
        LOG(LOG_LEVEL_WARNING, "render node: the session's DRM device %s "
            "is not a device; using %s", dev, node);
        return node;
    }
    /* A card node and its render node share a device directory in sysfs. */
    g_snprintf(path, sizeof(path), "/sys/dev/char/%u:%u/device/drm",
               major(st.st_rdev), minor(st.st_rdev));
    dir = opendir(path);
    if (dir == NULL)
    {
        LOG(LOG_LEVEL_WARNING, "render node: no %s for %s; using %s", path,
            dev, node);
        return node;
    }
    found = 0;
    while (!found && (ent = readdir(dir)) != NULL)
    {
        if (g_strncmp(ent->d_name, "renderD", 7) == 0)
        {
            g_snprintf(node, sizeof(node), "/dev/dri/%s", ent->d_name);
            found = 1;
        }
    }
    closedir(dir);
    if (!found)
    {
        LOG(LOG_LEVEL_WARNING, "render node: the session's GPU (%s) has "
            "none; using %s", dev, node);
        return node;
    }
    LOG(LOG_LEVEL_INFO, "render node: %s, the session's GPU (%s)", node,
        dev);
    return node;
}

/*****************************************************************************/
/* Is the encoder's render node driven by NVIDIA's driver (NVENC, not VA-API)?
   Asked of sysfs, not of the X server: xorgxrdp, which is the X server,
   waits for signal_ready() before it serves us */
static int
render_node_is_nvidia(void)
{
    char path[128];
    char link[256];
    struct stat st;
    ssize_t n;

    if (stat(xrdp_accel_assist_render_node(), &st) != 0)
    {
        return 0;
    }
    g_snprintf(path, sizeof(path), "/sys/dev/char/%u:%u/device/driver",
               major(st.st_rdev), minor(st.st_rdev));
    n = readlink(path, link, sizeof(link) - 1);
    if (n <= 0)
    {
        return 0;
    }
    link[n] = '\0';
    return g_strcmp(g_strrchr(link, '/') != NULL ? g_strrchr(link, '/') + 1
                    : link, "nvidia") == 0;
}
#endif

#if defined(XRDP_VAAPI)

/*****************************************************************************/
/* Start the VA-API encoder without the X server. With DISPLAY set, libva or
   its driver may contact the X server, and on X11 that is xorgxrdp, which
   waits for signal_ready() before it answers: hide DISPLAY until the encoder
   is up. It needs only the render node. */
static int
vaapi_init_without_x(void)
{
    char *display = g_strdup(g_getenv("DISPLAY"));
    int rv;

    unsetenv("DISPLAY");
    rv = xrdp_accel_assist_vaapi_init();
    if (display != NULL)
    {
        g_setenv("DISPLAY", display, 1);
        g_free(display);
    }
    return rv;
}

/*****************************************************************************/
/* "WxH" into width and height. Returns 0 if it parsed. */
static int
parse_size(const char *text, int *width, int *height)
{
    int w;
    int h;

    if (text == NULL || sscanf(text, "%dx%d", &w, &h) != 2 ||
            w < 64 || h < 64 || w > 8192 || h > 8192)
    {
        return 1;
    }
    *width = w;
    *height = h;
    return 0;
}

/*****************************************************************************/
/* The process that started us, as "pid starttime": the X server, or with
   -w the Wayland backend. Either is one session, and a pid alone could be
   reused. */
static int
parent_id(char *text, int bytes)
{
    char path[64];
    char stat_text[1024];
    char *p;
    int fd;
    int len;
    int field;
    int ppid = (int) getppid();

    g_snprintf(path, sizeof(path), "/proc/%d/stat", ppid);
    fd = g_file_open_ro(path);
    if (fd < 0)
    {
        return 1;
    }
    len = g_file_read(fd, stat_text, sizeof(stat_text) - 1);
    g_file_close(fd);
    if (len < 1)
    {
        return 1;
    }
    stat_text[len] = '\0';
    /* comm, the second field, may hold spaces: count on from its ")".
       starttime is field 22. */
    p = strrchr(stat_text, ')');
    for (field = 2; p != NULL && field < 22; field++)
    {
        p = strchr(p + 1, ' ');
    }
    if (p == NULL)
    {
        return 1;
    }
    g_snprintf(text, bytes, "%d %ld", ppid, atol(p + 1));
    return 0;
}

/*****************************************************************************/
/* The marker a passed self-test leaves, and what it holds: the X server
   the test ran under, the render node and the codecs tested. It goes to
   the session's socket directory, $XRDP_SOCKET_PATH, which sesexec sets
   for every session and which xorgxrdp and chansrv use too: per user under
   /run, so it is gone after a reboot. Without it, to the log directory. */
static int
selftest_marker(char *path, int path_bytes, char *key, int key_bytes,
                int avc444)
{
    const char *sockdir = g_getenv("XRDP_SOCKET_PATH");
    char dir[256];
    char id[64];

    if (parent_id(id, sizeof(id)) != 0)
    {
        return 1;
    }
    if (sockdir != NULL && g_directory_exist(sockdir))
    {
        g_snprintf(dir, sizeof(dir), "%s", sockdir);
    }
    else if (get_log_path(dir, 255) != 0)
    {
        return 1;
    }
    if (g_headless)
    {
        /* No X display in a Wayland session: name the marker after the
           compositor's socket, unique per session of a user */
        const char *wl = g_getenv("WAYLAND_DISPLAY");
        const char *base = (wl != NULL) ? strrchr(wl, '/') : NULL;

        base = (base != NULL) ? base + 1 : wl;
        g_snprintf(path, path_bytes,
                   "%s/xrdp-accel-assist.%s.selftest-passed", dir,
                   (base != NULL && base[0] != '\0') ? base : "wayland");
    }
    else
    {
        g_snprintf(path, path_bytes,
                   "%s/xrdp-accel-assist.%d.selftest-passed", dir,
                   g_display_num);
    }
    g_snprintf(key, key_bytes, "%s %s %s", id,
               xrdp_accel_assist_render_node(),
               avc444 ? "AVC420+AVC444" : "AVC420");
    return 0;
}

/*****************************************************************************/
/* Does the marker hold this key? */
static int
selftest_marker_matches(const char *path, const char *key)
{
    char text[256];
    int fd;
    int len;

    if (!g_file_exist(path))
    {
        return 0;
    }
    fd = g_file_open_ro(path);
    if (fd < 0)
    {
        return 0;
    }
    len = g_file_read(fd, text, sizeof(text) - 1);
    g_file_close(fd);
    if (len < 1)
    {
        return 0;
    }
    text[len] = '\0';
    if (text[len - 1] == '\n')
    {
        text[len - 1] = '\0';
    }
    return g_strcmp(text, key) == 0;
}

/*****************************************************************************/
/* Run the encoder self-test before signal_ready(), see
   xrdp_accel_assist_selftest.c: what it finds broken would otherwise show
   as a frozen picture once the session is ours. Without the X server, like
   the init above, so at a fixed size; --selftest tries others. AVC444 is
   tested too unless the session rules it out, since the client's
   capabilities are not known yet. XRDP_ACCEL_SELFTEST=0 skips the test.

   Once per X server: the X server waits for us while the test runs, on
   every reconnect, and within one X server the GPU, the driver and the
   session's settings stay the same. So a passed test leaves a marker, and
   a helper the same X server starts again finds it and skips the test. A
   marker from an earlier X server does not match and is replaced. The
   price: a stack that breaks later in the session, after a driver update
   or a GPU hang, is not caught on a reconnect. With -w, the Wayland
   backend (wlxrdp) takes the X server's place in all of this. */
static int
vaapi_selftest_without_x(void)
{
    const char *env = g_getenv("XRDP_ACCEL_AVC444");
    int avc444 = (env == NULL || g_strcmp(env, "0") != 0);
    char path[512];
    char key[256];
    int have_marker;
    char *display;
    int rv;

    if (!xrdp_accel_assist_selftest_enabled())
    {
        LOG(LOG_LEVEL_INFO, "selftest: skipped (XRDP_ACCEL_SELFTEST=0)");
        return 0;
    }
    have_marker = (selftest_marker(path, sizeof(path), key, sizeof(key),
                                   avc444) == 0);
    if (have_marker && selftest_marker_matches(path, key))
    {
        LOG(LOG_LEVEL_INFO, "selftest: passed earlier in this session (%s), "
            "not run again", key);
        return 0;
    }
    display = g_strdup(g_getenv("DISPLAY"));
    unsetenv("DISPLAY");
    rv = xrdp_accel_assist_selftest(1920, 1080, 1, 3, 0, NULL);
    if (rv == 0 && avc444)
    {
        rv = xrdp_accel_assist_selftest(1920, 1080, 2, 6, 0, NULL);
        if (rv != 0)
        {
            LOG(LOG_LEVEL_ERROR, "selftest: AVC420 encodes on this GPU but "
                "AVC444 does not. XRDP_ACCEL_AVC444=0 in sesman.ini "
                "[SessionVariables] keeps the session on hardware AVC420");
        }
    }
    if (display != NULL)
    {
        g_setenv("DISPLAY", display, 1);
        g_free(display);
    }
    if (have_marker && rv == 0)
    {
        char text[300];
        int fd = g_file_open_ex(path, 0, 1, 1, 1);

        g_snprintf(text, sizeof(text), "%s\n", key);
        if (fd < 0 || g_file_write(fd, text, g_strlen(text)) < 0)
        {
            LOG(LOG_LEVEL_WARNING, "selftest: cannot write %s, the test "
                "runs again on the next connect", path);
        }
        if (fd >= 0)
        {
            g_file_close(fd);
        }
    }
    else if (have_marker && g_file_exist(path))
    {
        g_file_delete(path);
    }
    return rv;
}

/*****************************************************************************/
/* xrdp-accel-assist --selftest [WxH [views [frames [stress [dumpfile]]]]]
   Run the self-test from a shell and report on the console, to try a GPU
   before any session depends on it. views: 1 = AVC420, 2 = AVC444,
   0 (default) = one after the other. A dumpfile needs views 1 or 2. */
static int
selftest_main(int argc, char **argv)
{
    struct log_config *logconfig;
    const char *log_level;
    int width = 1920;
    int height = 1080;
    int views = 0;
    int frames = 12;
    int stress = 0;
    const char *dump = NULL;
    int rv;

    g_init("xrdp_accel_assist");
    log_level = g_getenv("XRDP_ACCEL_ASSIST_LOG_LEVEL");
    logconfig = log_config_init_for_console(LOG_LEVEL_INFO, log_level);
    if (logconfig != NULL)
    {
        log_start_from_param(logconfig);
        log_config_free(logconfig);
    }
    if (argc > 2 && parse_size(argv[2], &width, &height) != 0)
    {
        g_writeln("usage: %s --selftest [WxH [views [frames [stress "
                  "[dumpfile]]]]]", argv[0]);
        return 2;
    }
    views = (argc > 3) ? g_atoi(argv[3]) : 0;
    frames = (argc > 4) ? g_atoi(argv[4]) : frames;
    stress = (argc > 5) ? g_atoi(argv[5]) : 0;
    dump = (argc > 6) ? argv[6] : NULL;
    if (frames < 1 || stress < 0 || views < 0 || views > 2 ||
            (dump != NULL && views == 0))
    {
        g_writeln("usage: %s --selftest [WxH [views [frames [stress "
                  "[dumpfile]]]]]", argv[0]);
        return 2;
    }
    unsetenv("DISPLAY");
    if (render_node_is_nvidia())
    {
        g_writeln("selftest: %s is an NVIDIA GPU (NVENC), which this test "
                  "does not cover", xrdp_accel_assist_render_node());
        return 2;
    }
    if (xrdp_accel_assist_vaapi_init() != 0)
    {
        g_writeln("selftest: FAIL (VA-API encoder init)");
        return 1;
    }
    rv = 0;
    if (views != 2)
    {
        rv = xrdp_accel_assist_selftest(width, height, 1, frames, stress,
                                        dump);
        g_writeln("selftest: AVC420 %s", rv == 0 ? "PASS" : "FAIL");
    }
    if (views != 1)
    {
        int rv2 = xrdp_accel_assist_selftest(width, height, 2, frames,
                                             stress, dump);

        g_writeln("selftest: AVC444 %s", rv2 == 0 ? "PASS" : "FAIL");
        rv = rv || rv2;
    }
    return rv ? 1 : 0;
}
#endif

/*****************************************************************************/
/* Die with the process that started us (Xorg, or wlxrdp). The kernel
   delivers it, so it works where nothing in the helper could notice: a
   helper whose X server aborted mid-frame was left asleep on a lock in the
   GL or encoder library for hours, holding an encoder session. */
static void
die_with_parent(void)
{
#if defined(HAVE_SYS_PRCTL_H) && defined(PR_SET_PDEATHSIG)
    pid_t parent = getppid();

    if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0)
    {
        return;
    }
    /* the parent may have gone before the call */
    if (getppid() != parent)
    {
        _exit(1);
    }
#endif
}

/*****************************************************************************/
int
main(int argc, char **argv)
{
    int xorg_fd;
    int xrdp_fd;
    int error;
    intptr_t robjs[16];
    int robj_count;
    intptr_t wobjs[16];
    int wobj_count;
    int timeout;
    struct xorgxrdp_info xi;

    die_with_parent();
#if defined(XRDP_VAAPI)
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0)
    {
        return selftest_main(argc, argv);
    }
#endif
    /* -d: frames from xorgxrdp (X pixmaps); -w: from a non-X frame source
       (the Wayland backend), as dma-bufs, with no X display */
    if (argc < 2 || (strcmp(argv[1], "-d") != 0 &&
                     strcmp(argv[1], "-w") != 0))
    {
        g_writeln("need to pass -d or -w");
        return 0;
    }
    g_headless = strcmp(argv[1], "-w") == 0;
    g_init("xrdp_accel_assist");

    if (xrdp_accel_assist_setup_log() != 0)
    {
        return 1;
    }
    LOG(LOG_LEVEL_INFO, "startup");
    g_memset(&xi, 0, sizeof(xi));
    g_signal_pipe(sigpipe_func);
    if (g_headless)
    {
#if defined(XRDP_ACCEL_HEADLESS)
        int drm_fd;
        int nvidia;
        struct gbm_device *gbm;

        /* EGL on the same render node the encoder uses; NVENC on NVIDIA's
           driver, VA-API on any other */
        nvidia = render_node_is_nvidia();
        LOG(LOG_LEVEL_INFO, "headless: render node %s, encoder %s",
            xrdp_accel_assist_render_node(), nvidia ? "NVENC" : "VA-API");
#if defined(XRDP_VAAPI)
        /* As with X: the encoder, and that it encodes, before EGL is up.
           Failing here leaves the Wayland backend on its CPU path. */
        if (!nvidia && vaapi_init_without_x() != 0)
        {
            LOG(LOG_LEVEL_ERROR, "VA-API encoder init failed");
            return 1;
        }
        if (!nvidia && vaapi_selftest_without_x() != 0)
        {
            LOG(LOG_LEVEL_ERROR, "VA-API encoder self-test failed; not "
                "starting, the session uses software encoding");
            return 1;
        }
#endif
        drm_fd = g_file_open_ex(xrdp_accel_assist_render_node(), 1, 1, 0, 0);
        gbm = (drm_fd >= 0) ? gbm_create_device(drm_fd) : NULL;
        if (gbm == NULL ||
                xrdp_accel_assist_x11_init_headless(gbm, nvidia) != 0)
        {
            LOG(LOG_LEVEL_ERROR, "headless (dma-buf) init failed");
            return 1;
        }
        LOG(LOG_LEVEL_INFO, "headless: frames arrive as dma-bufs");
        signal_ready();
#else
        LOG(LOG_LEVEL_ERROR, "-w needs a build with --enable-vaapi, or "
            "--enable-nvenc with --enable-wayland");
        return 1;
#endif
    }
    else
    {
#if defined(XRDP_VAAPI)
        /* The encoder before X: it needs only the render node, and X waits
           for signal_ready() before it answers us. NVIDIA (NVENC) is set up
           with X, after the signal, as before. */
        if (!render_node_is_nvidia() && vaapi_init_without_x() != 0)
        {
            LOG(LOG_LEVEL_ERROR, "VA-API encoder init failed");
            return 1;
        }
        /* And that it encodes, while failing still means software
           encoding. */
        if (!render_node_is_nvidia() && vaapi_selftest_without_x() != 0)
        {
            LOG(LOG_LEVEL_ERROR, "VA-API encoder self-test failed; not "
                "starting, the session uses software encoding");
            return 1;
        }
#endif
        signal_ready();
    }
    if (!g_headless && xrdp_accel_assist_x11_init() != 0)
    {
        LOG(LOG_LEVEL_ERROR, "xrdp_accel_assist_x11_init failed");
        return 1;
    }

    xorg_fd = g_atoi(g_getenv("XORGXRDP_XORG_FD"));
    LOG(LOG_LEVEL_INFO, "xorg_fd: %d", xorg_fd);
    xrdp_fd = g_atoi(g_getenv("XORGXRDP_XRDP_FD"));
    LOG(LOG_LEVEL_INFO, "xrdp_fd: %d", xrdp_fd);

    xi.xorg_trans = trans_create(TRANS_MODE_UNIX, 128 * 1024, 128 * 1024);
    xi.xorg_trans->sck = xorg_fd;
    xi.xorg_trans->status = TRANS_STATUS_UP;
    xi.xorg_trans->trans_data_in = xorg_data_in;
    xi.xorg_trans->header_size = 8;
    xi.xorg_trans->no_stream_init_on_data_in = 1;
    xi.xorg_trans->extra_flags = 1;
    xi.xorg_trans->callback_data = &xi;
    xi.xorg_trans->si = &(xi.si);
    xi.xorg_trans->my_source = XORGXRDP_SOURCE_XORG;

    xi.xrdp_trans = trans_create(TRANS_MODE_UNIX, 128 * 1024, 128 * 1024);
    xi.xrdp_trans->sck = xrdp_fd;
    xi.xrdp_trans->status = TRANS_STATUS_UP;
    xi.xrdp_trans->trans_data_in = xrdp_data_in;
    xi.xrdp_trans->no_stream_init_on_data_in = 1;
    xi.xrdp_trans->header_size = 4;
    xi.xrdp_trans->extra_flags = 1;
    xi.xrdp_trans->callback_data = &xi;
    xi.xrdp_trans->si = &(xi.si);
    xi.xrdp_trans->my_source = XORGXRDP_SOURCE_XRDP;

    for (;;)
    {
        robj_count = 0;
        wobj_count = 0;
        timeout = -1;
        error = trans_get_wait_objs_rw(xi.xorg_trans, robjs, &robj_count,
                                       wobjs, &wobj_count, &timeout);
        if (error != 0)
        {
            LOG(LOG_LEVEL_INFO, "trans_get_wait_objs_rw failed");
            break;
        }
        error = trans_get_wait_objs_rw(xi.xrdp_trans, robjs, &robj_count,
                                       wobjs, &wobj_count, &timeout);
        if (error != 0)
        {
            LOG(LOG_LEVEL_INFO, "trans_get_wait_objs_rw failed");
            break;
        }
        error = xrdp_accel_assist_x11_get_wait_objs(robjs, &robj_count);
        if (error != 0)
        {
            LOG(LOG_LEVEL_INFO, "xrdp_accel_assist_x11_get_wait_objs failed");
            break;
        }
        error = g_obj_wait(robjs, robj_count, wobjs, wobj_count, timeout);
        if (error != 0)
        {
            LOG(LOG_LEVEL_INFO, "g_obj_wait failed");
            break;
        }
        error = trans_check_wait_objs(xi.xorg_trans);
        if (error != 0)
        {
            LOG(LOG_LEVEL_INFO, "xorg_trans trans_check_wait_objs failed");
            break;
        }
        error = trans_check_wait_objs(xi.xrdp_trans);
        if (error != 0 && error != 10)
        {
            LOG(LOG_LEVEL_ERROR, "xrdp_trans trans_check_wait_objs failed");
            break;
        }
        error = xrdp_accel_assist_x11_check_wait_objs();
        if (error != 0)
        {
            LOG(LOG_LEVEL_ERROR, "xrdp_accel_assist_x11_check_wait_objs failed");
            break;
        }
    }
    LOG(LOG_LEVEL_INFO, "exit");
    return 0;
}
