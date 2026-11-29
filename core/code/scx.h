/* core/code/scx.h - SCX, the Sidecar's shipped-code blob (version 1; design "Sidecar code shipping", 2026-11-07).
 * A blob is one position-independent AArch64 image carried by a Rytm client mod, offered to the Pi by the companion,
 * kept on the Pi's card by its SHA-256 and loaded into the DSP library as one more block (core/code/code.h). This header
 * is C so that a blob's own sources can include it; the engine includes it from C++.
 *
 * File layout (little endian):
 *   0         struct scx_header (64 bytes)
 *   64        the image: code, read-only data and data, laid out from address 0 as the blob was linked
 *   64+image  relocs: reloc_count x uint32_t image offsets; each holds a 64-bit image offset, the loader adds the base
 *             (R_AARCH64_RELATIVE with the addend written in place; nothing else)
 *   then      imports: import_count x struct scx_import: the 64-bit slot at image offset `offset` gets the address of the
 *             engine export whose name hashes to `hash` (scx_hash), plus the addend already in the slot
 * The bss (bss_size zero bytes) follows the image in memory. Every offset in the header is an image offset except
 * reloc_off / import_off, which are file offsets.
 * Once loaded, the blob's memory is read + execute (its constructors ran while it was still writable), except with
 * flags SCX_F_DATA (2026-11-10, a C++ library with mutable globals such as stmlib's Random): [data_off, image_size +
 * bss_size) stays read + write. data_off is a multiple of SCX_DATA_ALIGN (the Pi's 64 KB code unit), above the entry
 * and below no code; a write below it, or a jump past it, faults.
 *
 * Rules every blob keeps from day one, so a sandbox (LFI, decided 2026-11-07) can be added to the loader later without
 * changing blob sources:
 *   1. no engine calls while rendering: process / set_param / midi / link_reset call nothing outside the blob (link
 *      memcpy and the math the blob needs into it); the export table is for make() and the constructors
 *   2. allocation only in make(): operator new / scx_alloc hand out the slot's own memory during make() and nothing
 *      after (null)
 *   3. memory reach = the blob's own image, the state make() built and the I/O buffers process() receives
 */
#ifndef SCX_H
#define SCX_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SCX_MAGIC 0x31584353u /* "SCX1" */
#define SCX_ABI 1             /* the engine ABI: struct scx_io, struct scx_block and the export table below */
#define SCX_NAME_MAX 8
#define SCX_PARAMS_MAX 64
#define SCX_CHANNELS 12
#define SCX_SLOT_IO 2
#define SCX_F_DATA 1u          /* header flags: a writable data part from data_off */
#define SCX_DATA_ALIGN 65536u

struct scx_header {
  uint32_t magic;          /* SCX_MAGIC */
  uint16_t abi;            /* SCX_ABI the blob was built for: the Pi refuses any other */
  uint16_t flags;          /* 0, or SCX_F_DATA */
  char name[SCX_NAME_MAX]; /* PLACE's name: upper case ASCII, NUL padded */
  uint32_t image_size;     /* bytes of image after the header */
  uint32_t bss_size;       /* zero bytes after the image */
  uint32_t entry;          /* image offset of scx_entry(), the one exported function */
  uint32_t init_off;       /* image offset of the constructors (64-bit pointers, relocated) */
  uint32_t init_count;
  uint32_t reloc_off;      /* file offset */
  uint32_t reloc_count;
  uint32_t import_off;     /* file offset */
  uint32_t import_count;
  uint32_t data_off;       /* SCX_F_DATA: image offset where the writable part starts; else 0 */
  uint32_t reserved[2];
};

struct scx_import {
  uint32_t hash;           /* scx_hash of the export's name */
  uint32_t offset;         /* image offset of the 64-bit slot */
};

/* One audio block, the engine's core::proc::Block as it is (the engine checks the layout). in: the box's Overbridge
 * IN channels, the box whose slot the block is in (read only; which carry its audio: scx_in_mask()); out: OUT, added to
 * (never cleared); sin / sout: this slot's own stereo input (what the
 * route summed into it) and output (zeroed before the call). A block normally reads sin and writes sout. */
struct scx_io {
  const float* in[SCX_CHANNELS];
  float* out[SCX_CHANNELS];
  int frames;
  const float* sin[SCX_SLOT_IO];
  float* sout[SCX_SLOT_IO];
};

struct scx_param {
  const char* name;        /* upper case, at most 8 */
  uint16_t def;            /* 0..16383 */
};

/* What scx_entry() returns: plain C, so the blob never depends on the engine's C++ layout. */
struct scx_block {
  uint32_t abi;            /* SCX_ABI */
  const char* name;        /* the same as the header's */
  uint32_t nparams;        /* up to SCX_PARAMS_MAX */
  const struct scx_param* params;
  uint32_t state_bytes;    /* make()'s state; it and what make() allocates fit the slot (1 MB less the adapter) */
  /* builds one voice / effect in mem (state_bytes, 64-byte aligned, zeroed); returns the state (normally mem) or null */
  void* (*make)(void* mem);
  void (*process)(void* state, const struct scx_io* io);           /* render side */
  void (*set_param)(void* state, int param, int value14);          /* render side, before process */
  /* render side, may be null: a routed keyboard's message (src its device number), or src 0x7F: the box's own trig for
     this slot (core/dsp's TRIG op: 0x90 note vel on a trig, 0x80 note 0 on a release) */
  void (*midi)(void* state, int src, int status, int d1, int d2);
  void (*link_reset)(void* state);                                 /* render side, may be null */
};

/* the blob's one entry point (its symbol name for the packer) */
const struct scx_block* scx_entry(void);

/* FNV-1a, 32 bits: the export names' hash */
static inline uint32_t scx_hash(const char* s) {
  uint32_t h = 2166136261u;
  while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; }
  return h;
}

/* The export table, ABI 1 (engine side: core/code/loader.cpp). Names as the linker sees them.
 *   allocation (make() only):  scx_alloc(size) scx_free(p) _Znwm _Znam _ZdlPv _ZdaPv _ZdlPvm _ZdaPvm
 *   C memory:                  memcpy memmove memset memcmp strlen
 *   math (float):              sinf cosf tanf atanf atan2f expf exp2f logf log2f log10f powf sqrtf fabsf floorf ceilf
 *                              fmodf tanhf roundf
 *   C++ runtime:               __cxa_pure_virtual __cxa_atexit (no-op: a blob is never torn down by its destructors)
 *   recording (process() only, S8g 2026-11-29; core/recstream/recstream.h):
 *                              scx_rec_open scx_rec_write scx_rec_close scx_rec_state scx_in_mask
 *   transport (process() only, S8g Pi wiring 2026-11-29): scx_transport
 * Added exports keep SCX_ABI 1: a blob built before them does not import them.
 */
void* scx_alloc(size_t n);
void scx_free(void* p);
/* The card-stream import: a WAV in the box's own folder, /.rytm/rec/<name>.wav (/.a4/rec/... for an A4), written by
 * the Pi's card core from what the block hands over in its process() calls. name: 1..32 of A-Z a-z 0-9 _ - and at
 * most one '/' (a take's folder); channels 1 or 2; bits 16 or 24. Streams opened in the same process() call and fed
 * the same frames start on the same frame and stay the same length (a full ring becomes silence, never a gap).
 * The stream ends at scx_rec_close, or when the block is freed. */
#define SCX_REC_FREE 0
#define SCX_REC_OPENING 1
#define SCX_REC_RECORDING 2
#define SCX_REC_CLOSING 3
#define SCX_REC_DONE 4
#define SCX_REC_FAILED 5
#define SCX_REC_GONE 255   /* not this block's handle, or reused */
int scx_rec_open(const char* name, int channels, int bits);         /* a handle > 0, or -1 (none free, bad args) */
int scx_rec_write(int h, const float* const* planes, int frames);   /* frames taken (the rest owed as silence), -1 */
int scx_rec_close(int h);                                           /* 1 closing, 0 not the block's open stream */
int scx_rec_state(int h);                                           /* SCX_REC_* */
unsigned scx_in_mask(void);   /* bit c: IN channel c carries the box's own audio (the Rytm 0xFFF, the A4 0xC3F) */
/* The block's own box's transport, to arm on: bits 0-7 SCX_STOP / SCX_PLAY / SCX_PAUSE (a stock box's MIDI START /
 * CONTINUE / STOP; MIDI tells no pause), bits 8-31 the box's starts so far (mod 2^24: a new value is a new START, even
 * when the STOP between fell between two process() calls). 0 outside process(). */
#define SCX_STOP 0
#define SCX_PLAY 1
#define SCX_PAUSE 2
unsigned scx_transport(void);

#ifdef __cplusplus
}
#endif
#endif
