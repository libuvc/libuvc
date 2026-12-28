/*********************************************************************
* Software License Agreement (BSD License)
*
*  Copyright (C) 2010-2012 Ken Tossell
*  All rights reserved.
*
*  Redistribution and use in source and binary forms, with or without
*  modification, are permitted provided that the following conditions
*  are met:
*
*   * Redistributions of source code must retain the above copyright
*     notice, this list of conditions and the following disclaimer.
*   * Redistributions in binary form must reproduce the above
*     copyright notice, this list of conditions and the following
*     disclaimer in the documentation and/or other materials provided
*     with the distribution.
*   * Neither the name of the author nor other contributors may be
*     used to endorse or promote products derived from this software
*     without specific prior written permission.
*
*  THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
*  "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
*  LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
*  FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
*  COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
*  INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
*  BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
*  LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
*  CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
*  LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
*  ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
*  POSSIBILITY OF SUCH DAMAGE.
*********************************************************************/
/**
\mainpage libuvc: a cross-platform library for USB video devices

\b libuvc is a library that supports enumeration, control and streaming
for USB Video Class (UVC) devices, such as consumer webcams.

\section features Features
\li UVC device \ref device "discovery and management" API
\li \ref streaming "Video streaming" (device to host) with asynchronous/callback and synchronous/polling modes
\li Read/write access to standard \ref ctrl "device settings"
\li \ref frame "Conversion" between various formats: RGB, YUV, JPEG, etc.
\li Tested on Mac and Linux, portable to Windows and some BSDs

\section roadmap Roadmap
\li Bulk-mode image capture
\li One-shot image capture
\li Improved support for standard settings
\li Support for "extended" (vendor-defined) settings

\section misc Misc.
\p The source code can be found at https://github.com/libuvc/libuvc/. To build
the library, install <a href="https://libusb.info/">libusb</a> 1.0+ and run:

\code
$ git clone https://github.com/libuvc/libuvc.git
$ cd libuvc
$ mkdir build
$ cd build
$ cmake -DCMAKE_BUILD_TYPE=Release ..
$ make && make install
\endcode

\section Example
In this example, libuvc is used to acquire images in a 30 fps, 640x480
YUV stream from a UVC device such as a standard webcam.

\include example.c

*/
#include <stdarg.h>

#ifdef __ANDROID__
#include <android/log.h>
#endif

/**
 * @defgroup init Library initialization/deinitialization
 * @brief Setup routines used to construct UVC access contexts
 */
#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

/** @internal
 * @brief Event handler thread
 * There's one of these per UVC context.
 * @todo We shouldn't run this if we don't own the USB context
 */
void *_uvc_handle_events(void *arg) {
  uvc_context_t *ctx = (uvc_context_t *) arg;

  while (!ctx->kill_handler_thread)
    libusb_handle_events_completed(ctx->usb_ctx, &ctx->kill_handler_thread);
  return NULL;
}

/** @brief Initializes the UVC context
 * @ingroup init
 *
 * @note If you provide your own USB context, you must handle
 * libusb event processing using a function such as libusb_handle_events.
 *
 * @param[out] pctx The location where the context reference should be stored.
 * @param[in]  usb_ctx Optional USB context to use
 * @return Error opening context or UVC_SUCCESS
 */
uvc_error_t uvc_init(uvc_context_t **pctx, struct libusb_context *usb_ctx) {
  uvc_context_t *ctx = calloc(1, sizeof(*ctx));

  if (!ctx) {
    *pctx = NULL;
    return UVC_ERROR_NO_MEM;
  }

  if (usb_ctx == NULL) {
    uvc_error_t ret = libusb_init(&ctx->usb_ctx);
    ctx->own_usb_ctx = 1;
    if (ret != UVC_SUCCESS) {
      free(ctx);
      *pctx = NULL;
      return ret;
    }
  } else {
    ctx->own_usb_ctx = 0;
    ctx->usb_ctx = usb_ctx;
  }

  ctx->num_transfer_bufs = LIBUVC_NUM_TRANSFER_BUFS;
  *pctx = ctx;

  return UVC_SUCCESS;
}

/** @brief Set how many transfers each stream queues at once
 * @ingroup init
 *
 * Applies to streams opened on this context afterwards, including those
 * opened by uvc_start_streaming(). Streams already open keep their count;
 * To give streams different counts, call this before opening each one.
 *
 * Each transfer has its own buffer of up to one frame (isochronous) or
 * dwMaxPayloadTransferSize bytes (bulk), so a lower count uses less memory
 * and fewer kernel resources, which helps where those are limited (e.g.
 * Android without root), at the cost of more risk of dropped data under
 * scheduling delays. The default is LIBUVC_NUM_TRANSFER_BUFS.
 *
 * @param ctx UVC context
 * @param num_bufs Number of transfers, at least 1
 * @return UVC_SUCCESS, or UVC_ERROR_INVALID_PARAM if @p num_bufs is below 1
 */
uvc_error_t uvc_set_num_transfer_bufs(uvc_context_t *ctx, int num_bufs) {
  if (num_bufs < 1)
    return UVC_ERROR_INVALID_PARAM;

  ctx->num_transfer_bufs = num_bufs;
  return UVC_SUCCESS;
}

/**
 * @brief Closes the UVC context, shutting down any active cameras.
 * @ingroup init
 *
 * @note This function invalides any existing references to the context's
 * cameras.
 *
 * If no USB context was provided to #uvc_init, the UVC-specific USB
 * context will be destroyed.
 *
 * @param ctx UVC context to shut down
 */
void uvc_exit(uvc_context_t *ctx) {
  uvc_device_handle_t *devh, *tmp;

  DL_FOREACH_SAFE(ctx->open_devices, devh, tmp) {
    uvc_close(devh);
  }

  if (ctx->own_usb_ctx)
    libusb_exit(ctx->usb_ctx);

  free(ctx);
}

/**
 * @internal
 * @brief Spawns a handler thread for the context
 * @ingroup init
 *
 * This should be called at the end of a successful uvc_open if no devices
 * are already open (and being handled).
 */
void uvc_start_handler_thread(uvc_context_t *ctx) {
  if (ctx->own_usb_ctx) {
    ctx->kill_handler_thread = 0;
    pthread_create(&ctx->handler_thread, NULL, _uvc_handle_events, (void*) ctx);
  }
}


#ifdef UVC_DEBUGGING
#define UVC_LOG_LEVEL_DEFAULT UVC_LOG_LEVEL_DEBUG
#else
#define UVC_LOG_LEVEL_DEFAULT UVC_LOG_LEVEL_NONE
#endif

/** @internal Most verbose level that is emitted; checked by uvc_log() */
volatile uvc_log_level_t uvc_log_level = UVC_LOG_LEVEL_DEFAULT;
static uvc_log_func_t *volatile uvc_log_func = NULL;
#define UVC_LOG_LINE_MAX_LEN 1024

/** @brief Send libuvc's log messages to a function of your own
 * @ingroup init
 *
 * By default, messages go to logcat on Android and to stderr elsewhere.
 * Installing a function does not enable logging: call uvc_log_set_level()
 * as well, unless libuvc was built with ENABLE_UVC_DEBUGGING, which enables
 * it from the start.
 *
 * The function may be called from any thread, including libuvc's event
 * handler thread, so it must be thread-safe. Set it before opening devices.
 *
 * @param func Function that receives each message, or NULL to restore the
 *   default output
 */
void uvc_log_set_function(uvc_log_func_t *func) {
  uvc_log_func = func;
}

/** @brief Set the most verbose level of messages that libuvc emits
 * @ingroup init
 *
 * The default is UVC_LOG_LEVEL_NONE, or UVC_LOG_LEVEL_DEBUG if libuvc was
 * built with ENABLE_UVC_DEBUGGING. Messages more verbose than the level are
 * discarded without being formatted, so leaving logging compiled in costs
 * little.
 *
 * @param log_level Most verbose level to emit, or UVC_LOG_LEVEL_NONE to
 *   discard all messages
 */
void uvc_log_set_level(uvc_log_level_t log_level) {
  uvc_log_level = log_level;
}

/** @brief Get the level set with uvc_log_set_level()
 * @ingroup init
 *
 * @return Most verbose level that is emitted
 */
uvc_log_level_t uvc_log_get_level(void) {
  return uvc_log_level;
}

/** @internal Last path component, for both '/' and '\\' separators. Unlike
 * POSIX basename(), it never modifies its argument and exists on Windows. */
static const char *uvc_log_basename(const char *path) {
  const char *base = path;
  const char *p;

  for (p = path; *p; p++) {
    if (*p == '/' || *p == '\\')
      base = p + 1;
  }
  return base;
}

#ifdef __ANDROID__
/** @internal Translate a libuvc log level to an Android log priority */
static android_LogPriority uvc_log_level_to_android(uvc_log_level_t log_level) {
  switch (log_level) {
  case UVC_LOG_LEVEL_NONE:
    return ANDROID_LOG_SILENT;
  case UVC_LOG_LEVEL_ERROR:
    return ANDROID_LOG_ERROR;
  case UVC_LOG_LEVEL_WARNING:
    return ANDROID_LOG_WARN;
  case UVC_LOG_LEVEL_INFO:
    return ANDROID_LOG_INFO;
  case UVC_LOG_LEVEL_DEBUG:
    return ANDROID_LOG_DEBUG;
  }
  return ANDROID_LOG_DEFAULT;
}
#endif

/** @internal Format a log message and pass it to the log function.
 * Called through UVC_DEBUG() and friends. Messages more verbose than
 * uvc_log_level are discarded before they are formatted.
 */
void uvc_log(uvc_log_level_t log_level, const char *filename, int line, const char *function,
             const char *format, ...) {
  if (log_level == UVC_LOG_LEVEL_NONE || log_level > uvc_log_level) {
    return;
  }

  char buf_line[UVC_LOG_LINE_MAX_LEN];
  uvc_log_func_t *func = uvc_log_func;
  va_list args;

  va_start(args, format);
  vsnprintf(buf_line, sizeof(buf_line), format, args);
  va_end(args);

  if (func) {
    func(log_level, filename, line, function, buf_line);
  } else {
#ifdef __ANDROID__
    __android_log_print(uvc_log_level_to_android(log_level), "libuvc", "[%s:%u] %s - %s",
                        uvc_log_basename(filename), line, function, buf_line);
#else
    fprintf(stderr, "[%s:%u] %s - %s\n",
            uvc_log_basename(filename), line, function, buf_line);
#endif
  }
}

