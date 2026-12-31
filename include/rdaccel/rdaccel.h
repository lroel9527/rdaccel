/*
 * rdaccel: low-bandwidth remote desktop streaming.
 *
 * This C header is the library's only stable interface. C++ applications may
 * prefer <rdaccel/rdaccel.hpp>, a header-only wrapper over these functions.
 *
 *   rda_host       capture (or be given) screen frames, encode, send
 *   rda_viewer     receive, decode, hand BGRA pictures to the application
 *   rda_transport  how the two talk: UDP, an in-process pipe, or yours
 *
 * Conventions
 *   - Every function that can fail returns rda_status (RDA_OK = 0, errors < 0).
 *     rda_last_error() gives a human-readable detail for the calling thread.
 *   - Structs that may grow start with `struct_size`. Fill them with the
 *     matching *_default() function, then change what you need; the library
 *     accepts structs from older headers (shorter struct_size).
 *   - Objects are opaque pointers created by *_create / *_connect / ... and
 *     released by *_destroy.
 *   - Callbacks receive the `user` pointer given with them and run on a
 *     library thread; see docs/integration.md for which one. None runs
 *     before the *_create call that set it up has returned, so callbacks
 *     may use the handle it wrote.
 *   - Pixels are BGRA, 8 bits per channel (byte order B, G, R, A in memory).
 */
#ifndef RDACCEL_RDACCEL_H_
#define RDACCEL_RDACCEL_H_

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#  define RDA_API
#elif defined(__GNUC__) || defined(__clang__)
#  define RDA_API __attribute__((visibility("default")))
#else
#  define RDA_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- version ------------------------------------------------------------ */

#define RDA_VERSION_MAJOR 3
#define RDA_VERSION_MINOR 11
#define RDA_VERSION_PATCH 0
/* "rc1" and so on for a pre-release, "" for a release. rda_version() does
 * not include it; rda_version_string() does ("1.0.0-rc1"). */
#define RDA_VERSION_PRERELEASE ""
#define RDA_MAKE_VERSION(major, minor, patch) \
  (((uint32_t)(major) << 16) | ((uint32_t)(minor) << 8) | (uint32_t)(patch))
#define RDA_VERSION RDA_MAKE_VERSION(RDA_VERSION_MAJOR, RDA_VERSION_MINOR, RDA_VERSION_PATCH)

/* The library's version as RDA_MAKE_VERSION() and as text ("0.2.0"). */
RDA_API uint32_t rda_version(void);
RDA_API const char* rda_version_string(void);
/* "macOS". */
RDA_API const char* rda_platform_name(void);
/* Monotonic clock in microseconds, the one the library uses. */
RDA_API uint64_t rda_now_us(void);

/* ---- errors and logging ------------------------------------------------- */

typedef enum rda_status {
  RDA_OK = 0,
  RDA_ERR_INVALID_ARG = -1,  /* null pointer, bad size, unknown option */
  RDA_ERR_NO_MEMORY = -2,
  RDA_ERR_UNSUPPORTED = -3,  /* e.g. no video encoder or decoder on this machine */
  RDA_ERR_PERMISSION = -4,   /* e.g. macOS Screen Recording not granted */
  RDA_ERR_CODEC = -5,        /* encoder or decoder failed */
  RDA_ERR_TRANSPORT = -6,    /* socket or connection error */
  RDA_ERR_TIMEOUT = -7,
  RDA_ERR_CLOSED = -8,       /* the connection or object is closed */
  RDA_ERR_AUTH = -9,
  RDA_ERR_PROTOCOL = -10,    /* incompatible peer or malformed data */
  RDA_ERR_BUSY = -11,        /* already running, or not connected yet */
  RDA_ERR_IO = -12           /* file could not be read or written */
} rda_status;

/* Constant name of a status, e.g. "RDA_ERR_TIMEOUT". */
RDA_API const char* rda_status_str(rda_status s);

/* Detail text for the last failing call on this thread ("" if none). Valid
 * until the next failing call on the same thread. */
RDA_API const char* rda_last_error(void);

typedef enum rda_log_level {
  RDA_LOG_ERROR = 0,
  RDA_LOG_WARN = 1,
  RDA_LOG_INFO = 2,
  RDA_LOG_DEBUG = 3
} rda_log_level;

/* Process-wide log sink. The library never prints by itself; without a sink
 * messages are dropped. Messages at most `max_level` are delivered, from any
 * thread, possibly concurrently. They never contain picture content, key
 * presses or message payloads. Pass fn = NULL to remove the sink. */
typedef void (*rda_log_fn)(void* user, rda_log_level level, const char* message);
RDA_API void rda_set_log(rda_log_fn fn, void* user, rda_log_level max_level);

/* ---- basic types -------------------------------------------------------- */

typedef struct rda_rect {
  int32_t x, y, w, h; /* physical pixels, origin top-left */
} rda_rect;

typedef struct rda_image {
  const uint8_t* data; /* BGRA */
  int32_t width;
  int32_t height;
  int32_t stride; /* bytes per row */
} rda_image;

/* Side length of the library's tiles in pixels. */
#define RDA_TILE_SIZE 64

/* ---- cursor ------------------------------------------------------------- */

typedef struct rda_cursor_image {
  int32_t width, height;       /* at most 256 x 256 */
  int32_t hotspot_x, hotspot_y; /* the pixel that sits at the pointer position */
  const uint8_t* bgra;         /* width * height * 4 bytes, premultiplied alpha */
} rda_cursor_image;

typedef struct rda_cursor_state {
  uint32_t struct_size;
  int32_t x, y;      /* host pixels, where the hotspot goes */
  int32_t visible;   /* 0 = hidden */
  uint64_t time_us;  /* host clock */
  uint64_t image_id; /* changes exactly when the image does; 0 = none yet */
  int32_t image_changed;
  const rda_cursor_image* image; /* valid during the callback; NULL if image_id == 0 */
  int32_t image_scale; /* 3.9. The image's pixels (its hotspot's too) per host
                          pixel: 1, or 2 with rda_viewer_config.sharp_cursor */
} rda_cursor_state;

/* Alpha-blends `c` with its hotspot at (x, y) into a BGRA picture. */
RDA_API void rda_draw_cursor(const rda_cursor_image* c, int32_t x, int32_t y, uint8_t* bgra,
                             int32_t width, int32_t height, int32_t stride);

/* ---- displays ----------------------------------------------------------- */

typedef struct rda_display_info {
  uint32_t struct_size;
  int32_t index;         /* for rda_host_config.display_index; 0 = primary */
  int32_t x, y;          /* origin on the desktop, in points */
  int32_t width, height; /* pixels */
  int32_t primary;       /* nonzero for index 0 */
  char name[64];         /* UTF-8, NUL-terminated, may be empty */
} rda_display_info;

/* The displays rda_host_start_capture() can capture, primary first. Set
 * out[0].struct_size (e.g. to sizeof(rda_display_info)): entries are written
 * that far apart, up to `capacity` of them. `*count` gets the number of
 * displays, also when it exceeds `capacity` (call with capacity 0 and
 * out NULL to ask). RDA_ERR_UNSUPPORTED when there is no display (no X
 * server, ...). */
RDA_API rda_status rda_list_displays(rda_display_info* out, size_t capacity, size_t* count);

/* ---- input -------------------------------------------------------------- */

typedef enum rda_input_kind {
  RDA_INPUT_MOUSE_MOVE = 1,
  RDA_INPUT_MOUSE_DOWN = 2,
  RDA_INPUT_MOUSE_UP = 3,
  RDA_INPUT_SCROLL = 4,
  RDA_INPUT_KEY_DOWN = 5,
  RDA_INPUT_KEY_UP = 6,
  /* Typed text: one Unicode scalar value in `code` (1..0x10FFFF, no
   * surrogates). For what the viewer's keyboard layout or IME produced; the
   * host types it whatever its own layout. Send a string one character at
   * a time. rda_viewer_send_input() returns RDA_ERR_UNSUPPORTED when the
   * host is older than 0.4 and cannot take it. Viewers should send every
   * printable character this way and keep key events for keys that type
   * nothing (Enter, Backspace, arrows, shortcuts with Ctrl/Command): a
   * printable key sent as a key event goes through the host's own input
   * method (Pinyin, Kana, ...) when one is active. */
  RDA_INPUT_TEXT = 7,
  /* 3.8. A pinch on the viewer's trackpad: delta_y is how much the scale
   * grows with this event, in 1/RDA_MAGNIFY_ONE (negative: shrinks), code one
   * of RDA_GESTURE_*, x and y where the pointer is. A pinch is one BEGAN, any
   * number of CHANGED, then ENDED or CANCELLED. rda_viewer_send_input()
   * returns RDA_ERR_UNSUPPORTED when the host is older than 3.8. */
  RDA_INPUT_MAGNIFY = 8,
  /* 3.9; a host older than that: as RDA_INPUT_MAGNIFY.
   * Two fingers moving on a trackpad, or a mouse as precise: delta_x and
   * delta_y in points (signs as RDA_INPUT_SCROLL), code RDA_SCROLL_CODE(fingers,
   * momentum): RDA_GESTURE_* of the fingers, or of the momentum the movement
   * goes on with after they have left (BEGAN, CHANGED, ENDED); 0 = none.
   * RDA_INPUT_SCROLL is for wheels, which turn in notches. */
  RDA_INPUT_PRECISE_SCROLL = 9,
  /* A double tap with two fingers: zoom to what is under the pointer. */
  RDA_INPUT_SMART_MAGNIFY = 10,
  /* Two fingers turning: delta_y in 1/RDA_ROTATE_ONE degree,
   * counterclockwise; code as RDA_INPUT_MAGNIFY. */
  RDA_INPUT_ROTATE = 11
} rda_input_kind;

#define RDA_GESTURE_BEGAN 1
#define RDA_GESTURE_CHANGED 2
#define RDA_GESTURE_ENDED 3
#define RDA_GESTURE_CANCELLED 4
#define RDA_GESTURE_MAY_BEGIN 5 /* RDA_INPUT_PRECISE_SCROLL: the fingers rest, nothing moves yet */
#define RDA_SCROLL_CODE(fingers, momentum) ((uint32_t)(fingers) | (uint32_t)(momentum) << 8)
#define RDA_ROTATE_ONE 1000 /* one degree */
#define RDA_MAGNIFY_ONE 100000 /* the scale grows by its own size: twice as large */

/* A viewer-side input event, delivered to the host. The library carries it;
 * injecting it into the host OS is the application's job. */
typedef struct rda_input_event {
  uint32_t struct_size;
  rda_input_kind kind;
  int32_t x, y;             /* host pixels (mouse events) */
  int32_t delta_x, delta_y; /* scroll, in wheel lines: y > 0 up, x > 0 right;
                               delta_y also the change of a pinch or a
                               rotation. Mouse buttons (3.9): delta_x is which
                               click in a row this is, by the viewer's count
                               (2: the second of a double click); 0: it does
                               not say, and the injector counts */
  uint32_t code;            /* RDA_BUTTON_* for mouse events; for keys a USB
                               HID usage (keyboard page 0x07), see below;
                               for RDA_INPUT_TEXT a Unicode scalar value,
                               for gestures a RDA_GESTURE_* or
                               RDA_SCROLL_CODE */
  uint32_t modifiers;       /* RDA_MOD_* bits held during the event */
} rda_input_event;

RDA_API void rda_input_event_default(rda_input_event* ev);

#define RDA_BUTTON_LEFT 1
#define RDA_BUTTON_RIGHT 2
#define RDA_BUTTON_MIDDLE 3
#define RDA_BUTTON_BACK 4
#define RDA_BUTTON_FORWARD 5

#define RDA_MOD_SHIFT 0x01u
#define RDA_MOD_CTRL 0x02u
#define RDA_MOD_ALT 0x04u  /* Option on macOS */
#define RDA_MOD_META 0x08u /* Command on macOS, Windows/Super key */
#define RDA_MOD_CAPS 0x10u /* Caps Lock is on */

/* Key codes on the wire are USB HID usages (0x04 = A, 0x28 = Enter,
 * 0xE0 = left Control, ...), the same on every OS. These convert native
 * codes. The from_* functions return 0 for an unknown key; the to_*
 * functions return RDA_KEYCODE_NONE when the OS has no such key. */
#define RDA_KEYCODE_NONE 0xFFFFFFFFu
/* macOS virtual key codes (kVK_*, NSEvent.keyCode, CGKeyCode). */
RDA_API uint32_t rda_keycode_from_mac(uint32_t mac_keycode);
RDA_API uint32_t rda_keycode_to_mac(uint32_t hid_usage);

/* ---- input injection ----------------------------------------------------- */

/* Optional: plays rda_input_event into the host OS, for applications that
 * do not inject input themselves: CGEvent, which needs the Accessibility
 * permission. Typical use: create one next to the host and call
 * rda_injector_inject() from on_input. */
typedef struct rda_injector rda_injector;

typedef struct rda_injector_config {
  uint32_t struct_size;
  int32_t display_index; /* 0; the display the host captures */
  /* The picture size the viewer's coordinates refer to: the host's
   * capture_width / capture_height when it scales. 0 = native size: the
   * display's own pixels, also after its resolution changes (macOS). */
  int32_t source_width, source_height;
} rda_injector_config;

RDA_API void rda_injector_config_default(rda_injector_config* config);
/* RDA_ERR_PERMISSION without the macOS Accessibility permission,
 * RDA_ERR_UNSUPPORTED for a display that does not exist. config may be NULL for the defaults. */
RDA_API rda_status rda_injector_create(const rda_injector_config* config, rda_injector** out);
RDA_API void rda_injector_destroy(rda_injector* injector); /* releases held keys and buttons */
/* Thread-safe. Scroll deltas are wheel lines (y > 0 up, x > 0 right).
 * Keys pass through as physical keys; RDA_INPUT_TEXT types the character
 * whatever the host's layout. macOS: while an input method is the current
 * input source, text is typed with the ASCII-capable layout selected (the
 * input method would otherwise take the characters as keystrokes), and the
 * input method comes back after a second without text, at the next key
 * event, or on destroy. That needs the main thread to run a run loop
 * (AppKit, dispatch_main, CFRunLoopRun); without one, text goes in as is.
 * RDA_ERR_UNSUPPORTED for a key or character the host cannot produce. */
RDA_API rda_status rda_injector_inject(rda_injector* injector, const rda_input_event* ev);

/* ---- keyboard input sources (1.2) ----------------------------------------- */

/* A keyboard layout (ABC, US) or input method mode (Pinyin, Kana): what
 * turns physical keys into characters. macOS only so far (Text Input
 * Sources); elsewhere these functions return RDA_ERR_UNSUPPORTED. On macOS
 * they need the main thread, or a main thread that runs a run loop (AppKit,
 * dispatch_main, CFRunLoopRun). */
typedef struct rda_input_source_info {
  uint32_t struct_size;
  char id[128];           /* "com.apple.inputmethod.SCIM.ITABC", "com.apple.keylayout.ABC" */
  char name[128];         /* localized, UTF-8, for display */
  char language[32];      /* its first language, BCP 47 ("zh-Hans", "en"); may be "" */
  int32_t input_method;   /* nonzero: composes text (Pinyin, Kana); 0: a plain layout */
  int32_t ascii_capable;  /* nonzero: types ASCII as is (ABC, US) */
} rda_input_source_info;

/* The input sources the user enabled and can switch to, as for
 * rda_list_displays(): set out[0].struct_size; *count gets the number of
 * sources, also when it exceeds `capacity`. */
RDA_API rda_status rda_list_input_sources(rda_input_source_info* out, size_t capacity, size_t* count);
/* The input source selected now. Set out->struct_size first. */
RDA_API rda_status rda_current_input_source(rda_input_source_info* out);
/* Selects an enabled input source by id for the keys the injector sends
 * next (and for the user at that computer: it is the system's selection).
 * It also ends the injector's own switch away from an input method for
 * RDA_INPUT_TEXT, so that choice is not undone later. RDA_ERR_INVALID_ARG
 * for a source that is not enabled there. Thread-safe. */
RDA_API rda_status rda_injector_select_input_source(rda_injector* injector, const char* id);
/* (3.3) Whether RDA_INPUT_TEXT first steps away from an input method to the
 * ASCII-capable layout (see rda_injector_inject; nonzero, the default) or
 * types into whatever source is current (0): for an input method of the
 * application's own that passes keys through, which stepping away would
 * replace with a layout that nothing brings back while only text comes.
 * Turning it off gives back an input method stepped away from. Thread-safe;
 * no effect where there are no input sources. */
RDA_API rda_status rda_injector_set_text_leaves_input_method(rda_injector* injector, int leaves);
/* (3.4) An input method that passes every key through (an application's
 * own, by input source id): while it is the current source, RDA_INPUT_TEXT
 * types into it as is, and only other input methods are stepped away from.
 * Narrower than rda_injector_set_text_leaves_input_method(0), which types
 * into any input method, also one that would compose the characters.
 * NULL or "" = none. Set while text is stepped away from that source, it
 * comes back at once. Thread-safe; no effect where there are no input
 * sources. */
RDA_API rda_status rda_injector_set_text_passthrough_source(rda_injector* injector, const char* id);

/* ---- connection --------------------------------------------------------- */

/* A host and a viewer shake hands (protocol version, optional auth token),
 * keep the connection alive and notice when the other side is gone. */
typedef enum rda_state {
  RDA_STATE_CONNECTING = 0,  /* waiting for the peer's handshake */
  RDA_STATE_CONNECTED = 1,
  RDA_STATE_DISCONNECTED = 2 /* final; create a new host or viewer to retry */
} rda_state;

/* Application messages: reliable, ordered, up to 16 MiB each, sent apart
 * from the picture so they do not hold it up. Types below
 * RDA_MSG_USER_FIRST are reserved for the library. */
#define RDA_MSG_CLIPBOARD_TEXT 1u /* UTF-8 text, no terminating NUL */
#define RDA_MSG_USER_FIRST 0x10000u
#define RDA_MSG_MAX_SIZE (16u * 1024u * 1024u)

/* ---- transport ---------------------------------------------------------- */

typedef struct rda_transport rda_transport;

/* Logical channels. A transport may give each its own ordered stream (so a
 * large video frame does not delay input) or multiplex them. */
typedef enum rda_channel {
  RDA_CHANNEL_CONTROL = 0,
  RDA_CHANNEL_INPUT = 1,
  RDA_CHANNEL_SURFACE = 2,
  RDA_CHANNEL_VIDEO = 3,
  RDA_CHANNEL_CURSOR = 4,
  RDA_CHANNEL_MESSAGE = 5 /* application messages; reliable like control */
} rda_channel;
#define RDA_CHANNEL_COUNT 6

typedef struct rda_transport_stats {
  uint32_t struct_size;
  int64_t bandwidth_bps;  /* estimated deliverable rate; 0 = unknown */
  uint32_t rtt_us;        /* smoothed round trip; 0 = unknown */
  uint64_t queued_bytes;  /* accepted but not yet on the wire */
  uint64_t bytes_in_flight;
  uint64_t packets_sent;
  uint64_t packets_lost;
  uint64_t packets_spurious; /* 1.3: of packets_lost, acknowledged after all (late,
                                not lost); packets_lost - packets_spurious is real loss */
  uint64_t fec_parity_sent;  /* 1.4: forward error correction packets sent */
  uint64_t fec_recovered;    /* 1.4: lost packets the peer rebuilt from them (no resend wait) */
} rda_transport_stats;

/* Receive callback handed to a transport. `ctx` is the library's. */
typedef void (*rda_receive_fn)(void* ctx, rda_channel ch, const uint8_t* bytes, size_t n);

/* Your own transport (QUIC, WebRTC data channel, relay, ...). Requirements:
 *   send          thread-safe; bytes on one channel arrive in order at the
 *                 peer, possibly split or merged differently. Return RDA_OK,
 *                 or RDA_ERR_CLOSED once the connection is gone. Carry every
 *                 channel number below 256 as is: later versions may add
 *                 channels after RDA_CHANNEL_COUNT.
 *   set_receiver  store fn + ctx and call fn on your thread for every
 *                 received chunk. Hold bytes that arrive before it is set.
 *                 fn == NULL clears it.
 *   close         stop sending and receiving.
 *   get_stats     optional (NULL): return 1 and fill `out` if you measure the
 *                 path; the host then adapts its bitrate.
 *   destroy       stop your threads, wait for a running receive call to
 *                 return, free `self`. Called exactly once. */
typedef struct rda_transport_vtable {
  uint32_t struct_size;
  rda_status (*send)(void* self, rda_channel ch, const uint8_t* bytes, size_t n);
  void (*set_receiver)(void* self, rda_receive_fn fn, void* ctx);
  void (*close)(void* self);
  int (*get_stats)(void* self, rda_transport_stats* out);
  void (*destroy)(void* self);
} rda_transport_vtable;

/* Wraps your implementation. On failure `destroy(self)` has been called. */
RDA_API rda_status rda_transport_custom(const rda_transport_vtable* vtable, void* self,
                                        rda_transport** out);

/* Two connected in-process endpoints. */
RDA_API rda_status rda_pipe_create(rda_transport** a, rda_transport** b);

/* UDP with loss recovery and BBR-style congestion control; reports stats, so
 * the host adapts its bitrate. Use on real networks. Host side: binds `port`
 * (IPv4 and IPv6) and returns at once; the first viewer that sends becomes
 * the peer. Create the host right away and watch on_state for
 * RDA_STATE_CONNECTED. */
RDA_API rda_status rda_udp_bind(uint16_t port, rda_transport** out);
RDA_API rda_status rda_udp_connect(const char* host, uint16_t port, rda_transport** out);
/* Uses your UDP socket (after NAT traversal, from a launcher, ...); taken
 * over (closed with the transport) only on success. A connected socket talks
 * to its peer; an unconnected one to the first sender, host side only.
 * viewer_side != 0 for the end that creates the viewer (must be connected). */
RDA_API rda_status rda_udp_from_fd(int fd, int viewer_side, rda_transport** out);

/* A host-side transport that writes the screen stream to a .rdstream file. */
RDA_API rda_status rda_recording_create(const char* path, rda_transport** out);

/* Using a transport directly (a relay, a test). Not needed when it is handed
 * to a host or viewer, which then owns it. */
RDA_API rda_status rda_transport_send(rda_transport* t, rda_channel ch, const uint8_t* bytes,
                                      size_t n);
RDA_API void rda_transport_set_receiver(rda_transport* t, rda_receive_fn fn, void* ctx);
RDA_API void rda_transport_close(rda_transport* t);
/* Returns 1 and fills `out` (set out->struct_size first) if the path is measured. */
RDA_API int rda_transport_get_stats(rda_transport* t, rda_transport_stats* out);
/* Frees a transport that was not handed to rda_host_create / rda_viewer_create. */
RDA_API void rda_transport_destroy(rda_transport* t);

/* ---- host --------------------------------------------------------------- */

typedef struct rda_host rda_host;

typedef struct rda_host_config {
  uint32_t struct_size;

  int32_t fps;             /* 60 */
  int64_t bitrate_bps;     /* 8 Mbps; the ceiling with adaptive bitrate */
  int32_t min_qp;          /* 24; video quality ceiling, 0 = encoder decides */

  /* rda_host_start_capture() only */
  int32_t capture_width;   /* 0 = native; otherwise scaled (even numbers) */
  int32_t capture_height;
  int32_t capture_cursor;  /* 0; draw the cursor into the picture */

  int32_t cursor_channel;  /* 1; send the cursor apart from the picture */
  int32_t cursor_poll_hz;  /* 120 */

  int32_t lossless;                /* 1; text and UI through the lossless layer */
  int32_t lossless_max_colors;     /* 256 */
  int32_t lossless_max_colors_hot; /* 4 */
  int32_t detect_moves;            /* 1; scrolling and moved windows as copies */
  int32_t refine_frames;           /* 8 */
  int32_t tile_cache;              /* 1 */
  int32_t refresh;                 /* 0 */
  int32_t progressive;             /* 1; fast video-only first picture, then exact */
  int32_t video_regions;           /* 1; video-like areas get their own stream */
  int32_t video_region_min_qp;     /* 27 */
  int64_t video_region_bitrate_bps; /* 0 = a share of bitrate_bps */

  int32_t adaptive_bitrate; /* 1; follow the transport's bandwidth estimate */
  int64_t min_bitrate_bps;  /* 300 kbps */
  int32_t max_queue_ms;     /* 50; skip frames rather than queue longer */

  /* Callbacks (all optional), each called with `user`. */
  void* user;
  /* Input from the viewer. Transport receive thread. */
  void (*on_input)(void* user, const rda_input_event* ev);
  /* Something on a background thread failed. `status` says what it means:
   *   RDA_ERR_UNSUPPORTED  no cursor channel (cursor source unavailable);
   *                        the picture keeps streaming
   *   RDA_ERR_CODEC        no encoder could be created. The picture stands
   *                        still; the host tries again every second and goes
   *                        on once one can be (up to 3.9 it had stopped, as
   *                        below). Reported once until then
   *   anything else        the host has stopped and will send no more
   *                        pictures; destroy it (not from this callback):
   *     RDA_ERR_PERMISSION  capture stopped: permission taken away (macOS)
   *     RDA_ERR_CLOSED      capture stopped: display gone, sharing ended
   * A picture that fails to encode is not reported here (it is logged and
   * counted in rda_host_stats.encode_errors; the next one is a keyframe),
   * nor is an encoder that stops working and is replaced. Capture or cursor
   * thread, or the one that sends a still screen again. */
  void (*on_error)(void* user, rda_status status, const char* message);

  /* Connection. */
  int32_t peer_timeout_ms; /* 10000; silence from a connected viewer = gone; 0 = never */
  /* Connection changes. `reason` is RDA_OK, or why it disconnected:
   * RDA_ERR_CLOSED (goodbye or transport closed), RDA_ERR_TIMEOUT,
   * RDA_ERR_PROTOCOL (incompatible version), RDA_ERR_AUTH (on_auth refused).
   * With keep_serving, RDA_STATE_DISCONNECTED is followed by
   * RDA_STATE_CONNECTING when the host waits for the next viewer.
   * Transport thread, the library's timer thread, or its serve thread. */
  void (*on_state)(void* user, rda_state state, rda_status reason);
  /* An application message from the viewer. Transport receive thread; those
   * sent with rda_viewer_send_input_message() (3.2) on the thread that calls
   * on_input, in order with the input events. */
  void (*on_message)(void* user, uint32_t type, const uint8_t* payload, size_t n);
  /* Decides whether a viewer may connect, from the token in its config;
   * nonzero = accept. NULL = accept everyone. Transport receive thread.
   * With a hook, nothing about the screen (its size, pictures, the cursor)
   * is sent before the viewer is accepted; the host holds the newest frame
   * and sends it once it is. */
  int (*on_auth)(void* user, const uint8_t* token, size_t n);

  /* Encryption. */
  /* 32 bytes both sides share (copied): everything is encrypted and
   * authenticated with XChaCha20-Poly1305 under fresh per-connection keys.
   * A peer with another key, or none, disconnects with RDA_ERR_AUTH or
   * RDA_ERR_PROTOCOL. NULL = plaintext, which UDP transports refuse
   * unless allow_plaintext is set (pipes, recordings, simulated and custom
   * transports never need it). */
  const uint8_t* encryption_key;
  int32_t allow_plaintext; /* 0 */

  /* rda_host_start_capture() only */
  int32_t display_index; /* 0 = primary display; see rda_list_displays() */

  /* 1: when the viewer goes (leaves, times out, is refused by on_auth, has
   * the wrong key), wait for the next one on the same port: on_state reports
   * RDA_STATE_DISCONNECTED with the reason, then RDA_STATE_CONNECTING. Capture
   * keeps running and the next viewer starts from a keyframe; stats keep
   * counting. Works with rda_udp_bind and an unconnected
   * rda_udp_from_fd socket; with other transports the first disconnect stays
   * final. 0: the first disconnect is final. */
  int32_t keep_serving; /* 1 */

  /* 1.1, rda_host_start_capture() only. 1: also capture this process's own
   * windows (a status menu, a statistics panel: what an application shows
   * on the shared screen). 0: leave them out, so a viewer in the same
   * process does not film itself. */
  int32_t capture_own_windows; /* 0 */

  /* 1.5. 1: text mode: little traffic with sharp text. Text and UI that
   * stand still, or change in a few places (typing), are reduced to 16 of
   * their own colours (more where 16 would show; only at edges, smooth
   * areas keep theirs), coded compactly and sent at once, also where they
   * share a tile with a picture, a shadow or an icon (3.1: by cells of 16 x
   * 16 pixels). Motion (a scroll, a zoom to full screen, a film) goes
   * through the video encoder as without text mode, at the same bitrate,
   * and what is text is sent again exactly once it stops. What is not text
   * gets the one picture: it is not refined or polished afterwards as
   * without text mode (3.1), so photos, icons and wallpaper look rougher
   * than there. The cursor is sent at most 60 times a second. See
   * rda_host_set_text_mode(). */
  int32_t text_mode; /* 0 */

  /* Never read: up to 3.10 the struct ended in 4 bytes of padding here, which
   * an older caller's struct_size covers and which may hold anything. */
  int32_t reserved1;

  /* 3.11. 1: take the viewer's voice, over a transport that carries datagrams
   * (as rda_viewer_config.audio); read it with rda_host_read_voice(). */
  int32_t voice; /* 0 */
} rda_host_config;

typedef struct rda_host_stats {
  uint32_t struct_size;
  uint64_t frames_captured;
  uint64_t frames_skipped;  /* no tile changed */
  uint64_t frames_encoded;
  uint64_t video_frames;
  uint64_t keyframes;
  uint64_t keyframe_requests;
  uint64_t encode_errors;
  uint64_t bytes_sent;
  uint64_t video_bytes;
  uint64_t lossless_bytes;
  uint64_t lossless_tiles;
  uint64_t moved_tiles;
  uint64_t cached_tiles;
  uint64_t refreshed_tiles;
  uint64_t progressive_tiles;
  uint64_t region_pictures;
  uint64_t region_bytes;
  uint64_t regions_opened;
  uint64_t regions_closed;
  uint64_t region_encode_us_total;
  uint64_t frames_dropped_congestion;
  uint64_t frames_resubmitted; /* re-sent from memory on a static screen */
  int64_t target_bitrate_bps;
  int64_t bandwidth_estimate_bps;
  uint32_t rtt_us;
  uint64_t cursor_updates;
  uint64_t cursor_images;
  uint64_t cursor_bytes;
  uint64_t encode_us_total;
  uint64_t lossless_us_total;
  uint64_t resolution_changes; /* frames of a new size started a new stream */
  uint64_t encoder_drops;      /* pictures a video encoder (full screen or area)
                                  chose not to produce (the next one catches up) */
  /* 1.1: the transport's packet counters for the current viewer (0 unless
   * the transport measures the path, as UDP does). Since 3.10 these, rtt_us
   * and the estimate are read when asked for, before with the last frame.
   * packets_lost / packets_sent is the loss rate. */
  uint64_t packets_sent;
  uint64_t packets_lost; /* detected lost and resent; on very short round trips this
                           * includes late acknowledgements */
  /* 1.3: of packets_lost, acknowledged after all (late, not lost: jitter,
   * reordering). packets_lost - packets_spurious is real loss. */
  uint64_t packets_spurious;
  /* 1.4: forward error correction (on long, lossy paths): parity packets
   * sent, and lost packets the viewer rebuilt from them without waiting
   * for a resend. */
  uint64_t fec_parity_sent;
  uint64_t fec_recovered;
  /* 1.13: sound (rda_host_start_audio), cumulative. audio_bytes are the
   * whole packets the host handed the transport and are also in bytes_sent
   * (as the picture's bytes are: no UDP/IP or encryption headers). */
  uint64_t audio_packets;
  uint64_t audio_bytes;
  uint64_t audio_frames;        /* encoded */
  uint64_t audio_frames_gated;  /* not sent: the computer was silent */
  uint64_t audio_red_bytes;     /* of audio_bytes: copies of the previous frame (on loss) */
  uint64_t audio_dropped_stale; /* waited too long in the transport (no peer yet) */
  /* 3.10: for the current viewer, everything handed to the socket and taken
   * from it: bytes_sent plus resends, parities, acknowledgements, headers and
   * encryption; not UDP/IP and a VPN's own headers. 0 unless the transport
   * measures the path. */
  uint64_t wire_bytes_sent;
  uint64_t wire_bytes_received;
  /* 3.11: the viewer's voice (rda_host_config.voice), as the sound in
   * rda_viewer_stats. */
  uint64_t voice_packets;
  uint64_t voice_bytes;
  uint64_t voice_lost;
  uint64_t voice_late;
  uint64_t voice_underruns;
  int32_t voice_buffer_ms;
  int32_t voice_target_ms;
} rda_host_stats;

RDA_API void rda_host_config_default(rda_host_config* c);

/* Creates a host sending over `transport`, which it takes over in every case
 * (also on failure). */
RDA_API rda_status rda_host_create(rda_transport* transport, const rda_host_config* config,
                                   rda_host** out);
/* Stops everything. No callback runs after it returns. Must not be called
 * from one of the host's callbacks. */
RDA_API void rda_host_destroy(rda_host* h);

/* Mode 1: the library captures the main display. RDA_ERR_PERMISSION without
 * the macOS Screen Recording permission. */
RDA_API rda_status rda_host_start_capture(rda_host* h);
RDA_API void rda_host_stop_capture(rda_host* h);

/* Mode 2: feed frames yourself. `dirty` (may be NULL) hints what changed.
 * A frame of another size than the last starts a new stream at that size
 * (new encoder, keyframe; the viewer gets on_stream_info again). Calls must
 * not overlap. */
RDA_API rda_status rda_host_submit_frame(rda_host* h, const rda_image* bgra,
                                         uint64_t capture_time_us, const rda_rect* dirty,
                                         size_t dirty_count);

/* The cursor, for applications that feed frames themselves. Thread-safe.
 * time_us 0 = now. The image is copied; resending the same one is free. */
RDA_API void rda_host_set_cursor(rda_host* h, int32_t x, int32_t y, int visible, uint64_t time_us);
RDA_API rda_status rda_host_set_cursor_image(rda_host* h, const rda_cursor_image* image);

/* The next encoded frame becomes a full refresh. */
RDA_API void rda_host_request_keyframe(rda_host* h);

/* 1.5. Turns text mode (rda_host_config.text_mode) on or off while
 * streaming; takes effect with the next frame. Turning it off refreshes the
 * whole picture with exact colours. Thread-safe. */
RDA_API void rda_host_set_text_mode(rda_host* h, int on);
RDA_API int rda_host_get_text_mode(const rda_host* h);
/* 3.8. 1: nobody sees the viewer's picture now (its window is hidden): no
 * picture is encoded or sent. Frames go on coming in (screen capture, or
 * rda_host_submit_frame); the newest is kept, and with 0 the viewer gets
 * what changed meanwhile, at once. Input, messages, sound and the cursor go
 * on. Thread-safe. */
RDA_API void rda_host_set_picture_paused(rda_host* h, int paused);

RDA_API rda_state rda_host_get_state(const rda_host* h);
/* Sends an application message to the viewer. Thread-safe. RDA_ERR_BUSY
 * before the connection is up (wait for RDA_STATE_CONNECTED), RDA_ERR_CLOSED
 * once disconnected, RDA_ERR_INVALID_ARG for a reserved type or n above
 * RDA_MSG_MAX_SIZE. */
RDA_API rda_status rda_host_send_message(rda_host* h, uint32_t type, const uint8_t* payload,
                                         size_t n);
/* 1.10: the same on the bulk channel, for large transfers (files): sent
 * after the picture, in what the path has to spare, so a transfer does not
 * slow the picture down and the transport's own congestion control sets
 * its speed. With a viewer older than 1.10 it goes as rda_host_send_message.
 * Messages of the two channels are not ordered with each other. */
RDA_API rda_status rda_host_send_bulk_message(rda_host* h, uint32_t type, const uint8_t* payload,
                                              size_t n);
/* 1.10: bytes of bulk messages accepted but not yet sent; -1 when not known
 * (a custom transport, or the viewer has no bulk channel). A sender keeps this short
 * (a fraction of a second at the path's rate) and sends more as it drains. */
RDA_API int64_t rda_host_bulk_queued_bytes(const rda_host* h);

/* Set out->struct_size first. Cumulative counters. */
RDA_API rda_status rda_host_get_stats(const rda_host* h, rda_host_stats* out);

/* Encoder in use, copied into buf (always terminated); "" before the first
 * frame. Returns the full length. */
RDA_API size_t rda_host_encoder_name(const rda_host* h, char* buf, size_t buf_size);

/* ---- viewer ------------------------------------------------------------- */

typedef struct rda_viewer rda_viewer;

typedef struct rda_frame_info {
  uint32_t struct_size;
  uint64_t frame_id;
  uint64_t capture_time_us; /* host clock */
} rda_frame_info;

typedef struct rda_viewer_config {
  uint32_t struct_size;
  /* Callbacks (all optional), each called with `user`. Pointers are valid
   * only during the call. on_stream_info and on_frame run on the library's
   * decode thread, one at a time; on_cursor and on_message on the transport
   * receive thread, so the pointer never waits for a picture to decode:
   * they may run while on_frame does (guard what they share). on_state: see
   * below. */
  void* user;
  /* The host's screen size, when the stream starts. */
  void (*on_stream_info)(void* user, int32_t width, int32_t height);
  /* A decoded full-screen picture; `changed` lists what differs from the
   * previous one (count 0 = everything). */
  void (*on_frame)(void* user, const rda_image* bgra, const rda_rect* changed,
                   size_t changed_count, const rda_frame_info* info);
  /* The host's cursor moved, hid or changed its image. */
  void (*on_cursor)(void* user, const rda_cursor_state* state);

  /* Connection. */
  int32_t peer_timeout_ms;   /* 10000; silence from the host = gone; 0 = never */
  const uint8_t* auth_token; /* sent to the host's on_auth (copied); may be NULL */
  size_t auth_token_len;     /* at most 4096 */
  /* Connection changes, as for the host. May also run on the library's
   * timer thread (a timeout), so not necessarily one at a time with the
   * callbacks above. */
  void (*on_state)(void* user, rda_state state, rda_status reason);
  /* An application message from the host. Transport receive thread. */
  void (*on_message)(void* user, uint32_t type, const uint8_t* payload, size_t n);

  /* Encryption, as for the host: the same 32-byte key, or NULL. */
  const uint8_t* encryption_key;
  int32_t allow_plaintext; /* 0 */

  /* Never read. Up to 1.12 these 4 bytes were the struct's unnamed tail
   * padding, included in an older caller's struct_size (as
   * rda_host_config.reserved0). */
  int32_t reserved0;
  /* 1.13. 1: take the host's sound, over a transport that carries datagrams
   * (UDP, simulated networks, pipes; not a custom transport). Read it
   * with rda_viewer_read_audio() or play it with rda_audio_player_create(). */
  int32_t audio; /* 0 */
  /* 3.9. 1: cursor images may be finer than the picture
   * (rda_cursor_state.image_scale): for drawing the picture of a screen that
   * is not HiDPI on one that is. */
  int32_t sharp_cursor; /* 0 */
  /* 3.11. 1: this viewer may send its user's voice, over a transport that
   * carries datagrams, to a host that takes it (rda_viewer_submit_voice()). */
  int32_t voice; /* 0 */
} rda_viewer_config;

typedef struct rda_viewer_stats {
  uint32_t struct_size;
  uint64_t frames_decoded;
  uint64_t decode_errors;
  uint64_t bytes_received;
  uint64_t decode_us_total;
  uint64_t keyframe_requests;
  /* 1.13: sound. audio_bytes is also in bytes_received. */
  uint64_t audio_packets;
  uint64_t audio_bytes;
  uint64_t audio_lost;      /* frames filled in by loss concealment */
  uint64_t audio_late;      /* frames that came after their time, or twice */
  uint64_t audio_underruns; /* ran dry in the middle of a sound */
  int32_t audio_buffer_ms;  /* waiting to be played now */
  int32_t audio_target_ms;  /* what the jitter buffer aims for */
  int32_t audio_drift_ppm;  /* playing faster (> 0) or slower to follow the host's clock */
  int32_t av_offset_ms;     /* how much later the sound plays than the picture (< 0: earlier) */
  /* 3.10: everything handed to the socket and taken from it (as in
   * rda_host_stats, from this side). */
  uint64_t wire_bytes_sent;
  uint64_t wire_bytes_received;
  /* 3.11: this side's voice: whole packets handed to the transport. */
  uint64_t voice_packets;
  uint64_t voice_bytes;
} rda_viewer_stats;

RDA_API void rda_viewer_config_default(rda_viewer_config* c);

/* Creates a viewer on `transport` (taken over in every case). `transport` may
 * be NULL to play recordings with rda_viewer_feed_recording().
 * RDA_ERR_UNSUPPORTED if no HEVC decoder is available. */
RDA_API rda_status rda_viewer_create(rda_transport* transport, const rda_viewer_config* config,
                                     rda_viewer** out);
/* No callback runs after it returns. Not from a viewer callback. */
RDA_API void rda_viewer_destroy(rda_viewer* v);

/* Input to the host; dropped unless connected. */
RDA_API rda_status rda_viewer_send_input(rda_viewer* v, const rda_input_event* ev);
/* RDA_STATE_CONNECTING for a viewer without transport. */
RDA_API rda_state rda_viewer_get_state(const rda_viewer* v);
/* Sends an application message to the host; as rda_host_send_message(). */
RDA_API rda_status rda_viewer_send_message(rda_viewer* v, uint32_t type, const uint8_t* payload,
                                           size_t n);
/* 1.10: as rda_host_send_bulk_message() and rda_host_bulk_queued_bytes(). */
RDA_API rda_status rda_viewer_send_bulk_message(rda_viewer* v, uint32_t type, const uint8_t* payload,
                                                size_t n);
RDA_API int64_t rda_viewer_bulk_queued_bytes(const rda_viewer* v);
/* 3.2: an application message on the input channel, so the host gets it in
 * order with the input events sent before and after it (an input method's
 * text, then the keys typed after it). It arrives through the host's
 * on_message, on the thread that calls on_input. Type rules as
 * rda_viewer_send_message(); at most 64 KiB (RDA_ERR_INVALID_ARG above).
 * RDA_ERR_UNSUPPORTED with a host older than 3.2; RDA_ERR_BUSY before the
 * host accepted the viewer. */
RDA_API rda_status rda_viewer_send_input_message(rda_viewer* v, uint32_t type, const uint8_t* payload,
                                                 size_t n);
/* Asks the host for a full refresh (the viewer also does it by itself after
 * decode errors). */
RDA_API void rda_viewer_request_keyframe(rda_viewer* v);
/* Decodes recording bytes synchronously on this thread. */
RDA_API rda_status rda_viewer_feed_recording(rda_viewer* v, const uint8_t* bytes, size_t n);
RDA_API rda_status rda_viewer_get_stats(const rda_viewer* v, rda_viewer_stats* out);
RDA_API size_t rda_viewer_decoder_name(const rda_viewer* v, char* buf, size_t buf_size);

/* ---- sound (1.13) -------------------------------------------------------- */

/* The host's sound to its viewer: 48 kHz stereo, Opus (CELT, low delay),
 * in datagrams of the transport (not resent, ahead of the picture, within
 * the congestion control, encrypted like the rest). Nothing is sent while
 * the computer is silent, nor to a viewer that did not ask for sound or
 * whose transport carries no datagrams (custom transports). See
 * docs/integration.md. */
#define RDA_AUDIO_SAMPLE_RATE 48000
#define RDA_AUDIO_CHANNELS 2
#define RDA_AUDIO_PROFILE_FULL 0  /* 10 ms frames, 160 kbps stereo */
#define RDA_AUDIO_PROFILE_SAVER 1 /* 20 ms frames, 96 kbps stereo */
#define RDA_AUDIO_SOURCE_APP 0    /* rda_host_submit_audio() */
#define RDA_AUDIO_SOURCE_SYSTEM 1 /* macOS 14.2: everything this computer plays */
#define RDA_AUDIO_SOURCE_TEST 2   /* a computed test signal; touches no device */
#define RDA_AUDIO_STATE_OFF 0
#define RDA_AUDIO_STATE_WAITING_PEER 1 /* no viewer, or one that takes no sound */
#define RDA_AUDIO_STATE_STARTING 2
#define RDA_AUDIO_STATE_RUNNING 3
#define RDA_AUDIO_STATE_PAUSED 4
#define RDA_AUDIO_STATE_NO_PERMISSION 5 /* macOS: System Audio Recording */
#define RDA_AUDIO_STATE_FAILED 6        /* retried every 2 s; see message */

typedef struct rda_audio_config {
  uint32_t struct_size;
  int32_t source;     /* RDA_AUDIO_SOURCE_SYSTEM */
  int32_t profile;    /* RDA_AUDIO_PROFILE_FULL */
  int32_t mute_local; /* 0; 1: this computer stays silent while its sound is captured
                         (only once the capture is known to have the permission) */
  const char* const* exclude_bundle_ids; /* NULL; applications not to capture (copied) */
  size_t exclude_bundle_id_count;
} rda_audio_config;

typedef struct rda_audio_status {
  uint32_t struct_size;
  int32_t state;       /* RDA_AUDIO_STATE_* */
  int32_t profile;
  int32_t silent;      /* running, and nothing is being sent: the computer is silent */
  int32_t bitrate_bps; /* the encoder's target now */
  int32_t frame_ms;    /* 10 or 20 */
  int32_t channels;    /* coded: 1 or 2 */
  int32_t muted_local; /* the capture mutes this computer right now */
  char message[160];   /* why, for FAILED and NO_PERMISSION */
} rda_audio_status;

RDA_API void rda_audio_config_default(rda_audio_config* c);
/* Sound for the host's viewer. Capture starts when a viewer that takes sound
 * is connected and stops when it leaves (with keep_serving, again for the
 * next one). RDA_ERR_UNSUPPORTED where the source does not exist (SYSTEM on
 * Linux) or the library was built without sound. Calling it again replaces
 * the configuration. */
RDA_API rda_status rda_host_start_audio(rda_host* h, const rda_audio_config* config);
RDA_API void rda_host_stop_audio(rda_host* h);
/* RDA_AUDIO_SOURCE_APP: 48 kHz, stereo, interleaved float, any number of
 * frames per call; capture_time_us on rda_now_us's clock. Calls must not
 * overlap. RDA_ERR_BUSY while no viewer takes sound (the frames are
 * dropped). */
RDA_API rda_status rda_host_submit_audio(rda_host* h, const float* interleaved, size_t frames,
                                         uint64_t capture_time_us);
/* RDA_AUDIO_PROFILE_*, from the next frame. Thread-safe. */
RDA_API void rda_host_set_audio_profile(rda_host* h, int profile);
/* 1: send nothing (the viewer cannot hear it); capture goes on. Thread-safe. */
RDA_API void rda_host_set_audio_paused(rda_host* h, int paused);
/* Set out->struct_size first. */
RDA_API rda_status rda_host_get_audio_status(const rda_host* h, rda_audio_status* out);

/* Viewer: fills `out` with exactly `frames` frames (48 kHz, stereo,
 * interleaved float), silence where there is none; returns how many were
 * sound. For an audio render thread: never blocks, allocates or logs.
 * play_time_us: when the first frame reaches the speaker (rda_now_us
 * clock), 0 = now. One caller at a time. A viewer without
 * rda_viewer_config.audio gets silence. */
RDA_API size_t rda_viewer_read_audio(rda_viewer* v, float* out, size_t frames, uint64_t play_time_us);

/* Optional, like rda_injector: plays the viewer's sound (it calls
 * rda_viewer_read_audio itself) on the default output device, following it
 * when it changes (macOS; elsewhere only the null device). The system's
 * volume applies; nothing is set. With null_device, or the environment
 * variable RDACCEL_AUDIO_NULL_OUTPUT=1 whatever null_device says, it opens no
 * device: a thread of its own takes 5 ms every 5 ms and throws it away
 * (tests, command-line tools). */
typedef struct rda_audio_player rda_audio_player;
typedef struct rda_audio_player_config {
  uint32_t struct_size;
  int32_t null_device; /* 0; 1: open no device, read and discard (tests) */
} rda_audio_player_config;
RDA_API void rda_audio_player_config_default(rda_audio_player_config* c);
/* RDA_ERR_UNSUPPORTED where there is no device to open (Linux without
 * null_device) or the library was built without sound. Destroy it before
 * the viewer. */
RDA_API rda_status rda_audio_player_create(rda_viewer* v, const rda_audio_player_config* config,
                                           rda_audio_player** out);
RDA_API void rda_audio_player_destroy(rda_audio_player* p);
/* 1: the default output is muted or at volume 0; 0: audible; -1: not known
 * (the null device). Read-only. Thread-safe. */
RDA_API int rda_audio_player_output_muted(const rda_audio_player* p);

/* ---- voice (3.11) --------------------------------------------------------- */

/* The viewer's voice to its host, the other way than the sound above: 48 kHz,
 * one channel, coded by the system's own Opus (macOS: AudioToolbox), in the
 * same datagrams. It goes where both sides have it switched on
 * (rda_viewer_config.voice, rda_host_config.voice) and the host is 3.11 or
 * later. */

/* Any number of samples per call; capture_time_us (rda_now_us clock): when
 * the first was captured. Encodes on the caller's thread: not for a real-time
 * one. RDA_ERR_BUSY while not connected, RDA_ERR_UNSUPPORTED if the host
 * takes no voice; the samples are dropped. Thread-safe. */
RDA_API rda_status rda_viewer_submit_voice(rda_viewer* v, const float* mono, size_t frames, uint64_t capture_time_us);
/* The microphone was closed: the host hears a clean end. More may follow. */
RDA_API void rda_viewer_end_voice(rda_viewer* v);
/* 32000; 24000 is still clear and takes a third less. Thread-safe. */
RDA_API void rda_viewer_set_voice_bitrate(rda_viewer* v, int32_t bps);
/* Host: fills `mono` with exactly `frames` samples, silence where there is
 * none; returns how many were sound. The caller sets the pace, as an audio
 * device does (every 5 to 20 ms); not on a real-time thread. One caller. */
RDA_API size_t rda_host_read_voice(rda_host* h, float* mono, size_t frames);

/* Optional, like rda_audio_player: this computer's microphone, open from
 * rda_microphone_open() to rda_microphone_close() and no longer. It is the
 * default input device, and the next one when that changes. */
#define RDA_MICROPHONE_DEVICE 0
#define RDA_MICROPHONE_TEST 1 /* a computed signal; opens no device */
#define RDA_MICROPHONE_STARTING 1
#define RDA_MICROPHONE_RUNNING 2
#define RDA_MICROPHONE_NO_DEVICE 3 /* this computer has none now; goes on when there is one */
#define RDA_MICROPHONE_FAILED 4    /* tried again every 2 s; see message */
typedef struct rda_microphone rda_microphone;
typedef struct rda_microphone_config {
  uint32_t struct_size;
  int32_t source; /* RDA_MICROPHONE_DEVICE; the environment variable
                     RDACCEL_AUDIO_NULL_INPUT=1 makes it _TEST whatever it says */
  /* 1: take what this computer plays out of what the microphone hears (macOS:
   * the system's voice processing). It takes over some seconds after the
   * microphone was opened; until then, and where it does not work, the
   * microphone is heard as it is. */
  int32_t cancel_echo; /* 1 */
  void* user;
  /* The sound: 48 kHz, one channel. On the microphone's own thread, not a
   * real-time one. */
  void (*on_sound)(void* user, const float* mono, size_t frames, uint64_t capture_time_us);
} rda_microphone_config;
typedef struct rda_microphone_status {
  uint32_t struct_size;
  int32_t state;           /* RDA_MICROPHONE_* */
  int32_t cancels_echo;    /* 1: the voice processing is what is heard */
  int32_t start_ms;        /* from opening it to the first sound; -1 = none yet */
  int32_t cancel_start_ms; /* ... to the voice processing taking over; -1 = not yet */
  float first_level_db;    /* mean level of the first 5 s of sound, dBFS */
  float level_db;          /* ... and of all after them */
  char message[160];
} rda_microphone_status;
RDA_API void rda_microphone_config_default(rda_microphone_config* c);
/* The application asks the user for the permission first (macOS:
 * AVCaptureDevice, NSMicrophoneUsageDescription): without it there is only
 * silence. Returns at once; how it goes is in the status. */
RDA_API rda_status rda_microphone_open(const rda_microphone_config* config, rda_microphone** out);
/* No callback runs after it returns. Not from the callback. */
RDA_API void rda_microphone_close(rda_microphone* m);
RDA_API rda_status rda_microphone_get_status(const rda_microphone* m, rda_microphone_status* out);

/* ---- recordings ---------------------------------------------------------- */

/* Reads a whole .rdstream file. Free *bytes with rda_free(). */
RDA_API rda_status rda_recording_read(const char* path, uint8_t** bytes, size_t* n);
RDA_API void rda_free(void* p);

/* ---- testing and benchmarks ----------------------------------------------- */
/* Not needed in a product: a simulated network and a synthetic desktop, for
 * an application's own tests. They are part of the stable ABI all the same. */

/* A simulated network path running the UDP protocol. */
typedef struct rda_bandwidth_step {
  int64_t at_ms; /* milliseconds after creation */
  int64_t bandwidth_bps;
} rda_bandwidth_step;

typedef struct rda_network_conditions {
  uint32_t struct_size;
  int64_t bandwidth_bps; /* 0 = unlimited */
  int32_t delay_ms;      /* one way */
  int32_t jitter_ms;     /* extra random delay; reorders packets */
  double loss;           /* random loss probability per packet */
  int32_t queue_ms;      /* bottleneck buffer */
  const rda_bandwidth_step* schedule;
  size_t schedule_len;
  uint32_t seed;
} rda_network_conditions;

RDA_API void rda_network_conditions_default(rda_network_conditions* c);
/* `congestion_control` = 0 sends as fast as data comes, for comparison. */
RDA_API rda_status rda_simulated_network_create(const rda_network_conditions* host_to_viewer,
                                                const rda_network_conditions* viewer_to_host,
                                                int congestion_control, rda_transport** host_end,
                                                rda_transport** viewer_end);

/* Renders frame `index` of a deterministic synthetic desktop into `bgra`
 * (width * height * 4 bytes, stride width * 4). With `incremental` != 0 the
 * buffer must hold frame index - 1 and only the changes are drawn. Writes up
 * to `max_rects` changed areas and their total count to `*rect_count`. */
RDA_API rda_status rda_test_pattern_render(uint64_t index, int32_t width, int32_t height,
                                           uint8_t* bgra, int incremental, rda_rect* rects,
                                           size_t max_rects, size_t* rect_count);

/* Enums cross the ABI as 4-byte ints. Building with -fshort-enums (or
 * anything else that makes them smaller) would break it, so refuse. */
#if defined(__cplusplus) && __cplusplus >= 201103L
#  define RDA_STATIC_ASSERT_(c, m) static_assert(c, m)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#  define RDA_STATIC_ASSERT_(c, m) _Static_assert(c, m)
#endif
#ifdef RDA_STATIC_ASSERT_
RDA_STATIC_ASSERT_(sizeof(rda_status) == 4, "rdaccel: enums must be 4 bytes");
RDA_STATIC_ASSERT_(sizeof(rda_log_level) == 4, "rdaccel: enums must be 4 bytes");
RDA_STATIC_ASSERT_(sizeof(rda_input_kind) == 4, "rdaccel: enums must be 4 bytes");
RDA_STATIC_ASSERT_(sizeof(rda_state) == 4, "rdaccel: enums must be 4 bytes");
RDA_STATIC_ASSERT_(sizeof(rda_channel) == 4, "rdaccel: enums must be 4 bytes");
#  undef RDA_STATIC_ASSERT_
#endif

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* RDACCEL_RDACCEL_H_ */
