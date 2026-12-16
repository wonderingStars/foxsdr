/*
 * cascade plugin ABI - the binary contract between the host application and a
 * separately distributed plugin binary (.dll / .so / .dylib).
 *
 * SPDX-License-Identifier: MIT
 *
 * LICENCE EXCEPTION - READ THIS IF YOU ARE WRITING A PLUGIN.
 * The application itself is licensed under PolyForm Noncommercial 1.0.0 (see
 * LICENSE at the repository root), which requires a paid licence for
 * commercial use. THIS HEADER IS DELIBERATELY EXEMPT and is MIT-licensed.
 * Every plugin must include it, so licensing it restrictively would mean no
 * one could write a commercial plugin without our permission - which would
 * kill the plugin ecosystem before it began. Copy this file into your project
 * and build against it freely, for any purpose, commercial or not. Doing so
 * grants you no rights to the rest of the application, and imposes none of
 * its terms on your plugin: your plugin is yours, under whatever licence you
 * choose, and that licence is displayed to users before they install it.
 *
 * THIS FILE IS THE WHOLE CONTRACT. It is deliberately a *pure C* header with
 * no includes beyond <stddef.h>/<stdint.h>, no C++ types, no STL, no
 * templates and no inline code, so a third-party author can copy this single
 * file into their own project - in C or C++, built with any compiler - and
 * have everything they need. Nothing else from the cascade tree is required,
 * and a plugin never links against the host.
 *
 * Why a C ABI at all: the host ships as a commercial binary built with one
 * specific MSVC toolset and one set of runtime flags. A C++ interface would
 * drag std::string layout, iostream state, the exception machinery and the
 * allocator across the boundary, all of which differ between compilers and
 * even between debug/release CRTs of the same compiler. Plain C structs of
 * fixed-width scalars and function pointers have one layout that every
 * toolchain on a given platform agrees on.
 *
 * ============================ RULES FOR PLUGINS ============================
 *
 * 1. Export exactly ONE symbol: cascade_plugin_query (see below). Everything
 *    else the plugin needs is reached through the function pointers it hands
 *    back. Exporting nothing else keeps future host versions free to change
 *    how plugins are discovered without breaking anybody.
 *
 * 2. NO EXCEPTION MAY CROSS THE BOUNDARY, ever, through any callback in this
 *    header, including cascade_plugin_query itself. C++ exceptions are not
 *    part of the C ABI: throwing through a C function pointer into a host
 *    frame is undefined behaviour, and in practice terminates the process.
 *    Wrap every callback body in `try { ... } catch (...) { ... }` and report
 *    the failure through the return value instead. The host cannot protect
 *    you from a throw across the boundary and does not try.
 *
 * 3. NO LONGJMP, no thread that outlives destroy(), no exit()/abort(), no
 *    modification of the host's process-wide state (locale, FPU control word,
 *    SEH handlers, working directory, std handles).
 *
 * 4. Every pointer the plugin returns in CascadePluginDesc must have STATIC
 *    storage duration: the host reads the descriptor immediately, but the
 *    strings must remain valid for as long as the module is loaded.
 *
 * 5. The plugin must state its licence truthfully (see `licence`). The host
 *    displays it verbatim. cascade itself is MIT and is sold commercially;
 *    what a user chooses to install into their own copy is their business,
 *    but the host must never hide what it loaded.
 *
 * ====================== THREADING AND LIFETIME CONTRACT ====================
 *
 * cascade_plugin_query is called once per module, from the host thread that
 * performs the scan, before any other call. It must be reentrant-safe only
 * in the trivial sense of "returns the same static pointer every time".
 *
 * A decoder instance (the void* from create) is owned by exactly one host
 * thread at a time and is never used concurrently from two threads. create
 * and destroy are called from the host's control thread; process, retune and
 * poll_text are called from a real-time audio/DSP thread, so they must not
 * block, allocate unboundedly, or perform I/O. destroy happens-after the last
 * process/retune/poll_text for that instance.
 *
 * THE GUI CAPABILITIES (track source, panel, instrument, basemap, track info) AND
 * THE HOST CLIENT'S attach - WHAT A HOST NOW GUARANTEES (FoxSDR, engine extraction
 * stage 4, the pump move's step P3; appended, nothing above changes). On a host with
 * an interface - the desktop application - every instance of these capabilities is
 * created, polled and destroyed on ONE host thread, the interface's (GUI) thread:
 * create() and destroy() are called by that thread BETWEEN its frames, never from
 * inside one of the instance's own poll_* / get_* calls and never while another
 * thread is in one, and a handle is never used from two threads at once. They used
 * to be created and destroyed from "the host's control thread" like a decoder's,
 * beside the GUI's polls; a host that moves its control work onto a thread of its own
 * can no longer do that safely, and does not. attach() of the host-client capability
 * is called by the same thread, before any capability's create() of the same rebuild
 * on that thread, and MAY be called again with the same pointer. A host
 * never unmaps a module while one of these instances (or the basemap or track-info
 * client) is alive: it has its interface thread destroy them all first, and
 * unmaps the module only after that thread says it has - so destroy() and every
 * call a plugin's code makes from it run with the module mapped, and a host that
 * cannot reach that point (its interface is not running frames) does not unmap the
 * module at all, it waits. A host with NO interface (a headless engine) creates
 * and destroys these instances from its control thread and never polls them.
 * DECODERS ARE UNCHANGED: create and destroy come from the host's control thread, as
 * above.
 *
 * ====================== ABI 3 - WHAT CHANGED, AND WHY ======================
 *
 * Version 3 exists to be THE LAST BREAKING VERSION. Versions 1 and 2 each
 * added a capability as a trailing pointer in CascadePluginDesc, which grew
 * the struct, which meant an older host reading a newer descriptor would read
 * past the end of it - so the only safe rule was to refuse any version that
 * was not an exact match, and every new capability became a flag day for every
 * plugin ever built.
 *
 * That does not scale, and the third capability is what forced the issue.
 * Version 3 therefore moves the tables OUT of the descriptor:
 *
 *   - CascadePluginDesc no longer has `decoder` and `iqDecoder` members. It
 *     carries `capabilityCount` and `capabilityTables`, a counted array of
 *     CascadeCapabilityEntry - each one a {capability bit, table size, table
 *     pointer}. The struct is now a fixed 56 bytes on 64-bit and stays that
 *     size however many capabilities are added later.
 *   - Unknown capability bits are IGNORED rather than refused. The host uses
 *     what it recognises and never dereferences a table it does not
 *     understand, so a plugin built for a later host still works here for
 *     whatever it has in common.
 *   - Each entry carries its own tableSize. If one table ever has to grow,
 *     only plugins using THAT table lose THAT capability; everything else
 *     keeps working.
 *
 * The consequence worth stating plainly: after this, adding a capability needs
 * a new bit and a new table type, and needs NO new ABI version. Nobody's
 * plugin stops loading. If a table's shape turns out to be wrong, it gets a
 * new bit rather than a bigger struct, and old and new can be declared side by
 * side by the same plugin.
 *
 * Version 3 also adds CASCADE_CAP_IMAGE_DECODER, for decoders whose output is
 * a picture rather than text - SSTV, Meteor-M LRPT, HRPT, the GOES products.
 *
 * MOVING A VERSION-2 PLUGIN TO VERSION 3 - the complete list:
 *   1. Recompile against this header.
 *   2. Replace the trailing `&decoderApi` / `&iqApi` members of the static
 *      descriptor with a capability table:
 *
 *        static const CascadeCapabilityEntry kCaps[] = {
 *            {CASCADE_CAP_DECODER, (uint32_t)sizeof(CascadeDecoderApi), &kAudioApi},
 *        };
 *        ... , CASCADE_CAP_DECODER, 1u, kCaps };
 *
 *      structSize is sizeof(CascadePluginDesc) and changes on its own.
 *   3. Nothing else. CascadeDecoderApi and CascadeIqDecoderApi are
 *      byte-for-byte unchanged in layout and semantics, so the decoder code
 *      itself needs no changes at all.
 *
 * There is deliberately no compatibility shim for versions 1 and 2: see the
 * versioning policy at CASCADE_PLUGIN_ABI_VERSION below.
 */

#ifndef CASCADE_PLUGIN_ABI_H
#define CASCADE_PLUGIN_ABI_H

#include <stddef.h> /* size_t  */
#include <stdint.h> /* uint32_t, int32_t */

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ABI version. The host REFUSES, with a message, any plugin whose
 * abiVersion is not EXACTLY equal to the host's value - not "less than or
 * equal", not "same major". A best-effort match is how a struct layout change
 * turns into a memory-corruption bug that surfaces days later in unrelated
 * code; refusing to load is the only outcome that is always safe.
 *
 * Bump this for ANY change to the structs, the callback signatures, or the
 * documented semantics of either.
 *
 * VERSIONING POLICY, stated once so nobody has to infer it. Every plugin built
 * against version 1 or 2 is refused by a version-3 host, including one that
 * only ever used facilities version 3 still has. That is deliberate:
 *
 *   - The descriptor CHANGED SHAPE in each of those versions - it grew in 2,
 *     and in 3 the trailing table pointers were replaced by a counted array.
 *     An older plugin's descriptor is therefore not the layout this header
 *     describes, and reading it as if it were is an out-of-bounds read of the
 *     plugin's image. The host cannot know from the bytes alone which layout
 *     it is holding; it knows only what abiVersion claims, which is precisely
 *     why abiVersion is checked FIRST and why the check is exact.
 *   - "Load it anyway if it only uses the old fields" means every future
 *     change has to be audited against every past layout, forever. Refusing
 *     is one rule with no matrix.
 *   - The cost is a recompile against this header - seconds of work, and the
 *     catalogue's plugins are all maintained in-tree precisely so that cost
 *     falls on the maintainers rather than on users. The cost of the
 *     alternative is a memory-corruption bug in a paying customer's receiver.
 *
 * WHY THIS SHOULD BE THE LAST TIME. The rule above is safe but expensive, and
 * version 3 removes the thing that kept triggering it. The descriptor is now
 * fixed-size, capabilities live behind a counted array, unknown bits are
 * ignored, and each table carries its own size. A future capability is
 * additive: new bit, new table type, NO version bump, nothing stops loading.
 * If you find yourself about to increment this constant, check first whether
 * a new capability bit would do the job instead - it almost certainly will.
 *
 * The refusal is reported with BOTH numbers ("host requires exactly 3, plugin
 * reports 2"), so an author never has to guess what happened.
 */
#define CASCADE_PLUGIN_ABI_VERSION 3

/* The one exported symbol's name, as the host looks it up. */
#define CASCADE_PLUGIN_ENTRY_NAME "cascade_plugin_query"

/*
 * Canonical way to get one capability's table out of a descriptor, defined
 * here so the host, the plugins and their tests all read the array the same
 * way instead of each hand-rolling the loop and each getting the malformed
 * cases subtly differently.
 *
 * Returns NULL unless the entry names EXACTLY this one capability and carries
 * a non-NULL table. The caller must still check the table's own structSize
 * before casting - that is per-capability and cannot be done here.
 *
 * Declared below CascadePluginDesc; see the definition after the struct.
 */
#define CASCADE_HAVE_CAPABILITY_LOOKUP 1

/* Export decoration for the plugin's definition of the entry point. */
#if defined(_WIN32)
#define CASCADE_PLUGIN_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define CASCADE_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define CASCADE_PLUGIN_EXPORT
#endif

/*
 * Capability bits. A plugin sets one bit per facility it provides and supplies
 * a matching entry in the descriptor's capability table.
 *
 * UNKNOWN BITS ARE IGNORED, NOT REFUSED - changed in version 3, and the reason
 * version 3 exists. In versions 1 and 2 each capability was a trailing pointer
 * in the descriptor, so adding one GREW the struct, so an older host reading a
 * newer descriptor would read off the end of it. Refusing outright was then the
 * only safe answer, and every new capability meant a new ABI version and a
 * flag day for every plugin in existence.
 *
 * Version 3 moves the tables out of the struct and behind a counted array (see
 * CascadeCapabilityEntry). The descriptor is now a FIXED size for ever, so a
 * plugin declaring a capability this host has never heard of is no longer a
 * malformed descriptor - it is simply a plugin that does more than this host
 * can use. The host uses the bits it knows, ignores the rest, and never
 * dereferences a table it does not understand.
 *
 * The practical consequence: adding a capability after this is ADDITIVE. It
 * needs a new bit and a new table type, and it does NOT need a new ABI version
 * and does NOT stop any existing plugin from loading. This should be the last
 * breaking change to this header.
 */
#define CASCADE_CAP_DECODER 0x00000001u
#define CASCADE_CAP_IQ_DECODER 0x00000002u
#define CASCADE_CAP_IMAGE_DECODER 0x00000004u
#define CASCADE_CAP_TRACK_SOURCE 0x00000008u
#define CASCADE_CAP_PANEL 0x00000010u
#define CASCADE_CAP_HOST_CLIENT 0x00000020u
#define CASCADE_CAP_PRESET 0x00000040u
#define CASCADE_CAP_BASEMAP 0x00000080u
#define CASCADE_CAP_TRACK_INFO 0x00000100u
#define CASCADE_CAP_INSTRUMENT 0x00000200u
#define CASCADE_CAP_AUDIO_OUT 0x00000400u
#define CASCADE_CAP_AUDIO_PROCESSOR 0x00000800u /* host API level 1 - see below */
#define CASCADE_CAP_SETTINGS_UI 0x00001000u /* host-drawn settings fields - see below */
#define CASCADE_CAP_RECEIVER_LOCATOR 0x00002000u /* may read receiverLocator - see below */
#define CASCADE_CAP_TX_AUDIO 0x00004000u /* host API level 2: transmit audio under an operator-armed grant - see below */
#define CASCADE_CAP_IMAGE_INPUT 0x00008000u /* optional input for a plugin's primary image */
#define CASCADE_CAP_TRACK_PHOTO 0x00010000u /* a target's photo, on the track-info handle */
#define CASCADE_CAP_SETTING_CHOICES 0x00020000u /* named options for settings-form fields (wiring lane C, 0.99.109) - see "Named choices" below the settings form */
#define CASCADE_CAP_NOTICES 0x00040000u /* notices the HOST shows and passes the user's answer back for (0.99.118) - see "Notices" below the named choices */
#define CASCADE_CAP_TRACK_EXTRA 0x00080000u /* more facts about the tracks the track source gave: vertical rate, selected altitude and heading (0.99.121) - see "CASCADE_CAP_TRACK_EXTRA" below the track source */
#define CASCADE_CAP_ALL_KNOWN 0x000FFFFFu /* OR of every bit THIS host knows */

/*
 * A FLAG, NOT A CAPABILITY: CASCADE_FLAG_PRIVATE_DATA (bit 31, host 0.99.109; engine wiring W2).
 *
 * A plugin that handles identifiers of people or devices (a Remote ID serial, a trunked radio's subscriber id, a meter number, a Bluetooth
 * address) sets this bit in `capabilities` beside the capabilities it really has. It has no table and provides nothing by itself, so it is
 * NOT part of CASCADE_CAP_ALL_KNOWN (the module census asks every capability bit for a table and this one has none) and an older host
 * ignores it like any bit it does not know. A host that knows it keeps this plugin's decoded text, tracks and pictures for its own
 * windows (memory only, as always) and does NOT hand them to the web page mirror ("decoded", "tracks", /api/image), to a REMOTE engine-API
 * session (its decoder lines arrive empty) or to the diagnostics a person copies. It does not change what the plugin may do and does not
 * make the plugin's own files private: a plugin still never prints to stderr or stdout and never puts an identifier into a setting
 * (docs/PLUGIN-API.md, "Private data").
 */
#define CASCADE_FLAG_PRIVATE_DATA 0x80000000u

/*
 * The four bits above 0x04 were added WITHOUT an ABI bump, which is the whole
 * claim ABI 3 made and this is the proof of it: they are new entries in the
 * capability table, the descriptor did not change size, and every plugin built
 * before they existed still loads and runs untouched.
 *
 * They also change what a plugin IS. Up to here a plugin was a decoder - bytes
 * in, text or pictures out. TRACK_SOURCE and PANEL let a plugin contribute to
 * the user interface, and HOST_CLIENT lets it act on the receiver. A satellite
 * tracker is the case that forced all three: it consumes no signal at all, it
 * needs a map and a table of passes, and it has to Doppler-correct the VFO.
 *
 * A plugin declaring ONLY these and no decoder is therefore legitimate and
 * must load.
 *
 * CASCADE_CAP_AUDIO_OUT (0x400) is the newest, added the same way and for the
 * same kind of reason: a decoder could hand the host text, pictures, map
 * targets, a window or an instrument face, and could not hand it SOUND. A
 * DAB/DAB+ decoder produces PCM - that is its entire output - and until this
 * bit existed the only thing it could do with it was write a WAV file and
 * leave the speakers playing the raw OFDM hiss the demodulator made of a
 * digital carrier. See CascadeAudioOutApi below.
 *
 * CASCADE_CAP_AUDIO_PROCESSOR (0x800) came with HOST API LEVEL 1 (FoxSDR
 * 0.99.31), the same way: a plugin that TRANSFORMS the demodulated audio in
 * place - a voice filter, a de-hisser, a level meter that also rides the gain
 * - rather than replacing it. See CascadeAudioProcessorApi below, and the
 * "HOST API LEVEL 1" section above CascadeHostApi for the rest of what that
 * level added and why it did not need a new ABI version.
 *
 * CASCADE_CAP_SETTINGS_UI (0x1000, FoxSDR 0.99.43) closes the one gap Level 1
 * left: a plugin could keep a setting (settings_get/settings_set) but had no
 * way to let the USER type one in - a PSK Reporter-style plugin needs a
 * callsign from somewhere and the ABI offered it nothing but its own decoded
 * text stream. A plugin now declares a small table of CascadeSettingSpec
 * entries and the host draws real editable fields for them, wherever that
 * plugin's other controls already appear, backed by the SAME settings store
 * settings_get/settings_set already read and write - this bit adds an entry
 * point for the user, not a second store. See CascadeSettingsUiApi below.
 *
 * CASCADE_CAP_RECEIVER_LOCATOR (0x2000, FoxSDR 0.99.43) is a PURE PERMISSION
 * BIT - no table, no create/destroy, nothing to validate at load. It gates one
 * field CascadeHostApi::get_state already fills: CascadeReceiverState's
 * receiverLocator (a 6-character Maidenhead grid of wherever the receiver's
 * position is set) and its CASCADE_STATE_LOCATOR_KNOWN flag are filled ONLY
 * for a client whose plugin declared this bit; every other plugin's copy
 * comes back with receiverLocator empty and the flag clear, however good the
 * position is, exactly as if no position were set at all. Without this bit a
 * receiver locator was going to every CASCADE_CAP_HOST_CLIENT plugin whether
 * it asked for one or not - a PSK Reporter-style plugin has a real reason to
 * want the user's grid square (it goes into the very report the plugin sends
 * out), but a plugin that only wants to move the VFO has no business reading
 * where the user lives, and the ABI must not hand it over by accident. A
 * plugin declaring this bit ALONE, with no CASCADE_CAP_HOST_CLIENT, gets
 * nothing from it - there is no client for the check to gate, the same way a
 * CASCADE_CAP_PRESET-only or CASCADE_CAP_SETTINGS_UI-only plugin is refused as
 * providing nothing usable.
 *
 * CASCADE_CAP_TX_AUDIO (0x4000, FoxSDR 0.99.74, HOST API LEVEL 2) is the first
 * capability that lets a plugin cause RADIO FREQUENCY to leave the machine, and
 * it is built to be the hardest one to use by accident: a separate per-plugin
 * grant (off by default), an arming window the OPERATOR opens on the TRANSMIT
 * page and that closes itself, and a host that - not the plugin - chooses the
 * frequency, the power and the mode. See CascadeTxAudioApi below for the whole
 * contract, and CASCADE_STATE_TX_GRANTED / _TX_ARMED / _TRANSMITTING for what
 * the plugin is told. A plugin declaring it with no decoder capability for it to
 * ride on is refused at load, with that reason.
 *
 * CASCADE_CAP_TRACK_PHOTO (0x10000, FoxSDR 0.99.98) adds a photograph to the
 * details of a target the user opened, with the photographer credited and the
 * photo's own page one click away. It rides on the CASCADE_CAP_TRACK_INFO
 * instance and is refused without it. See CascadeTrackPhotoApi below.
 */

/*
 * Rate bounds the host range-checks the tables against. A plugin that asks
 * for something outside these is refused at load time rather than at the
 * first block, because "your decoder wants 3 GS/s" is a message an author can
 * act on and a silent no-audio is not.
 *
 * Audio (CascadeDecoderApi.requiredRateHz): integer Hz, 0 or [1e3, 1e6].
 *
 * IQ (CascadeIqDecoderApi.requiredRateHz / preferredRateHz): 0 or
 * [8e3, 61.44e6]. Those are exactly the input rates the host's own DSP chain
 * accepts, so the upper bound is not arbitrary - it is the fastest stream the
 * application will ever have to hand out. 2.4 MS/s (ADS-B, RTL-SDR) and
 * 2.048 MS/s (DAB) sit comfortably inside it.
 */
#define CASCADE_AUDIO_RATE_MIN_HZ 1000u
#define CASCADE_AUDIO_RATE_MAX_HZ 1000000u
#define CASCADE_IQ_RATE_MIN_HZ 8000.0
#define CASCADE_IQ_RATE_MAX_HZ 61440000.0

/*
 * ONE CAPABILITY, ONE ENTRY. The descriptor carries a counted array of these
 * instead of a pointer per capability, which is what makes the descriptor a
 * fixed size and every future capability additive.
 *
 * `tableSize` is sizeof the pointed-to table AS THE PLUGIN COMPILED IT. The
 * host compares it against its own sizeof for that capability and, on a
 * mismatch, SKIPS THAT ONE CAPABILITY while still using the others. That is
 * the second half of the forward-compatibility story: if a table ever has to
 * grow, only the plugins using that table lose that facility, instead of every
 * plugin in the catalogue failing to load.
 *
 * A table that needs to change incompatibly should get a NEW capability bit
 * rather than a bigger struct, and then old and new can be declared side by
 * side by the same plugin.
 */
typedef struct CascadeCapabilityEntry {
    /* Exactly ONE CASCADE_CAP_* bit. An entry naming two capabilities, or
     * none, is malformed and the host skips it. */
    uint32_t capability;

    /* sizeof(the table `table` points at), as the plugin compiled it. */
    uint32_t tableSize;

    /* The capability's API table: CascadeDecoderApi for CASCADE_CAP_DECODER,
     * CascadeIqDecoderApi for CASCADE_CAP_IQ_DECODER, and so on. Static
     * storage, non-NULL. Typed as void* because the array is heterogeneous;
     * the host casts only after matching BOTH the bit and tableSize. */
    const void *table;
} CascadeCapabilityEntry;

/*
 * Pixel formats an image decoder may produce. Deliberately only two, both
 * trivially uploadable as a texture with no conversion table and no palette:
 * a weather-satellite or SSTV frame is either luminance or RGB.
 */
#define CASCADE_IMAGE_GRAY8 1u  /* 1 byte per pixel */
#define CASCADE_IMAGE_RGB24 2u  /* 3 bytes per pixel, R,G,B */

/* Sanity bounds the host range-checks a produced image against, so a corrupt
 * width/height cannot make the host allocate or read absurd amounts. An LRPT
 * frame is ~1568 px wide and an HRPT line ~2048; 16384 leaves generous room. */
#define CASCADE_IMAGE_MAX_DIM 16384u

/*
 * An image handed from plugin to host. The PIXELS ARE OWNED BY THE PLUGIN and
 * borrowed by the host only until release_image() is called for that image, so
 * nothing is copied on the boundary and neither side frees the other's memory.
 */
typedef struct CascadeImage {
    /* sizeof(CascadeImage) as the HOST compiled it; the host fills this in
     * before calling poll_image so the plugin can tell what it is filling. */
    uint32_t structSize;

    uint32_t width;   /* 1..CASCADE_IMAGE_MAX_DIM */
    uint32_t height;  /* 1..CASCADE_IMAGE_MAX_DIM */
    uint32_t format;  /* CASCADE_IMAGE_GRAY8 or CASCADE_IMAGE_RGB24 */

    /* Bytes per row. May exceed width * bytesPerPixel for alignment; must not
     * be less. The host reads `height` rows of width*bpp bytes at `stride`
     * intervals from `pixels`. */
    uint32_t stride;

    /* 0 while the image is still being received, 1 when finished. A slow-scan
     * mode takes tens of seconds per frame, and showing it building is the
     * difference between "working" and "frozen", so partial frames are
     * expected and are not an error. */
    int32_t complete;

    /* Increments per image. Lets the host tell a new frame from an update to
     * the one it is already displaying. */
    uint64_t sequence;

    /* width*height*bpp bytes readable at `stride` per row. Valid until
     * release_image() for this image, or until destroy(). Never NULL. */
    const uint8_t *pixels;
} CascadeImage;

/*
 * CASCADE_CAP_DECODER - a text decoder.
 *
 * Shape: demodulated real audio in, UTF-8 text lines out. This deliberately
 * carries no DSP objects across the boundary (no filters, no complex types,
 * no buffers the host owns), which is what keeps the ABI small enough to
 * freeze. It covers the decoders worth shipping separately - POCSAG/FLEX
 * pagers, RDS-style data, M17 metadata, CTCSS/DCS reporting - because all of
 * them are "audio in, text out" once the analog demodulator has run.
 *
 * The host feeds the post-demodulation, post-squelch audio stream: mono,
 * 32-bit float, nominally in [-1, +1] but NOT hard-clipped, at the rate the
 * decoder asked for in requiredRateHz (the host resamples). Samples are
 * contiguous and consecutive; block sizes vary between calls.
 *
 * EVERY function pointer here must be non-NULL, and none of them may throw.
 */
typedef struct CascadeDecoderApi {
    /* sizeof(CascadeDecoderApi) as the PLUGIN compiled it. Checked. */
    uint32_t structSize;

    /*
     * Audio sample rate the decoder needs, in Hz; the host resamples to it
     * and passes it to create(). 0 means "any rate", in which case the host
     * passes whatever it already has. Must be 0 or in
     * [CASCADE_AUDIO_RATE_MIN_HZ, CASCADE_AUDIO_RATE_MAX_HZ].
     */
    uint32_t requiredRateHz;

    /*
     * Creates one decoder instance for the given rate in Hz. Returns an
     * opaque handle, or NULL on failure (the host then reports the plugin as
     * unusable rather than calling anything else on it). Never throws.
     */
    void *(*create)(uint32_t rateHz);

    /*
     * Consumes `count` consecutive audio samples from `samples`. The pointer
     * is borrowed and valid only for the duration of the call - copy what you
     * need. `count` may be 0. Called from a real-time thread: no blocking, no
     * I/O, no unbounded allocation. Never throws.
     */
    void (*process)(void *handle, const float *samples, size_t count);

    /*
     * Retrieves decoded text. Writes at most `cap` bytes of UTF-8 into `buf`
     * and returns the number of bytes written:
     *     > 0  that many bytes were written
     *     = 0  nothing pending (the normal case; must be cheap)
     *     < 0  the decoder has failed permanently; the host stops polling it
     * No NUL terminator is written and none is expected - the host uses the
     * returned length. Output is text with '\n' as the line separator; a
     * partial line at the end of a poll is allowed and is continued by the
     * next one. Must never write more than `cap` bytes, and must split only
     * on a UTF-8 code point boundary. The host always passes cap >= 256.
     * Never throws.
     */
    int32_t (*poll_text)(void *handle, char *buf, size_t cap);

    /*
     * Destroys an instance created by create(). Called exactly once per
     * handle, after the last process/poll_text on it. Never throws.
     */
    void (*destroy)(void *handle);
} CascadeDecoderApi;

/*
 * CASCADE_CAP_IQ_DECODER - a text decoder fed COMPLEX BASEBAND (new in v2).
 *
 * Shape: interleaved float32 I/Q in, UTF-8 text lines out. Same output
 * contract as the audio decoder, entirely different input: this stream is the
 * receiver's raw baseband, before any demodulator, at the device's own sample
 * rate. It is what a mode needs when "the audio" does not exist as a concept:
 * ADS-B (2 MS/s, pulse-position modulation on the magnitude envelope), DAB
 * (2.048 MS/s OFDM), burst modes whose framing lives below the demodulator.
 *
 *   ***********************************************************************
 *   *  THE INTERLEAVING RULE - the single thing authors get wrong.        *
 *   *                                                                     *
 *   *  process(h, interleavedIq, frames) passes ONE array of              *
 *   *      2 * frames  floats,  laid out  I0, Q0, I1, Q1, I2, Q2, ...     *
 *   *                                                                     *
 *   *  `frames` counts COMPLEX SAMPLES, not floats and not bytes. The     *
 *   *  buffer is frames * 2 * sizeof(float) bytes long. Sample n is       *
 *   *  ( interleavedIq[2*n], interleavedIq[2*n + 1] ).                    *
 *   *                                                                     *
 *   *  Reading `frames` floats instead of 2*frames processes half the     *
 *   *  signal; treating it as `frames` bytes walks off the end. Both      *
 *   *  mistakes are silent. The layout is bit-compatible with a           *
 *   *  C99 `float _Complex[]` and with C++ `std::complex<float>[]`, so    *
 *   *  a reinterpret_cast of the pointer to either is legitimate and is   *
 *   *  the intended way to consume it in C++.                             *
 *   ***********************************************************************
 *
 * Scaling and spectrum: nominally in [-1, +1] per component but NOT
 * hard-clipped, and with no AGC applied - a decoder that needs amplitude
 * (ADS-B does) sees the true relative envelope. DC (bin zero) corresponds to
 * the RF frequency passed as centerHz; positive frequencies are above it.
 * Samples are contiguous and consecutive with no gaps between calls; block
 * sizes vary between calls and may be zero.
 *
 * Rates: the host delivers the stream at its input rate, which it passes to
 * create() and which is guaranteed to equal requiredRateHz when that is
 * non-zero. Set requiredRateHz to 0 to accept whatever the device is running
 * at (and then honour the rate create() was given); set preferredRateHz to
 * advertise what you would rather have - it is a hint the host may ignore
 * entirely, and it never changes what create() is told.
 *
 * THREADING - identical rules to the audio table, and they matter more here
 * because the block rate is the DEVICE rate, not the audio rate. create() and
 * destroy() come from the host's control thread. process(), retune() and
 * poll_text() are called from the real-time DSP thread and are serialised
 * with respect to each other (never concurrent), so they need no internal
 * locking - and must not block, must not allocate, must not perform I/O, and
 * must not throw. At 2 MS/s a 1024-frame block is roughly 500 microseconds of
 * budget; a mutex, a malloc or a log line will be heard as an audio dropout
 * in the rest of the application.
 *
 * EVERY function pointer here must be non-NULL EXCEPT retune, which may be
 * NULL if the decoder does not care where the receiver is tuned. The host
 * checks for NULL before every retune call.
 */
typedef struct CascadeIqDecoderApi {
    /* sizeof(CascadeIqDecoderApi) as the PLUGIN compiled it. Checked.
     * (Four bytes of padding follow on every 64-bit target, before the first
     * double; the host never reads them and they need not be initialised.) */
    uint32_t structSize;

    /*
     * Baseband sample rate the decoder REQUIRES, in Hz. 0 means "any rate":
     * the host passes whatever the device is running at and the decoder must
     * cope. Non-zero means the host feeds this decoder only when the input
     * rate equals it exactly. Must be 0 or in
     * [CASCADE_IQ_RATE_MIN_HZ, CASCADE_IQ_RATE_MAX_HZ].
     *
     * A double, not an integer, because SDR rates are not all integers:
     * 2.4e6 is, but a resampled 1.2288e6/1.5 is not, and rounding a rate is
     * how a bit clock drifts.
     */
    double requiredRateHz;

    /*
     * The rate the decoder would PREFER, in Hz - purely advisory. Meaningful
     * mainly alongside requiredRateHz == 0: "I work at anything, but I decode
     * best at 2.4 MS/s". The host may surface it, may retune the device to
     * it, and may ignore it completely; it is never what create() is told.
     * 0 means "no preference". Must be 0 or in the same range as above.
     */
    double preferredRateHz;

    /*
     * Creates one decoder instance. rateHz is the baseband sample rate the
     * stream will actually arrive at (equal to requiredRateHz when that is
     * non-zero) and centerHz is the RF frequency currently at DC. Returns an
     * opaque handle, or NULL on failure (the host then reports the plugin as
     * unusable rather than calling anything else on it). Never throws.
     */
    void *(*create)(double rateHz, double centerHz);

    /*
     * Consumes `frames` complex samples from `interleavedIq`, which holds
     * 2 * frames floats as I,Q,I,Q,... - see THE INTERLEAVING RULE above. The
     * pointer is borrowed and valid only for the duration of the call - copy
     * what you need. `frames` may be 0. Real-time thread: no blocking, no
     * I/O, no allocation. Never throws.
     */
    void (*process)(void *handle, const float *interleavedIq, size_t frames);

    /*
     * Tells the decoder the receiver moved: centerHz is the new RF frequency
     * at DC, effective from the next process() call. MAY BE NULL if the
     * decoder does not care (a decoder that only looks at the envelope
     * usually does not); the host checks before calling. Called on the same
     * thread as process(), never concurrently with it, under the same
     * real-time rules. Never throws.
     */
    void (*retune)(void *handle, double centerHz);

    /*
     * Retrieves decoded text. Byte-for-byte the same contract as
     * CascadeDecoderApi::poll_text: at most `cap` bytes of UTF-8 written,
     * return > 0 = bytes written, 0 = nothing pending (must be cheap), < 0 =
     * failed permanently and the host stops polling. No NUL is written or
     * expected; '\n' separates lines; split only on a code point boundary;
     * the host always passes cap >= 256. Never throws.
     */
    int32_t (*poll_text)(void *handle, char *buf, size_t cap);

    /*
     * Destroys an instance created by create(). Called exactly once per
     * handle, after the last process/retune/poll_text on it. Never throws.
     */
    void (*destroy)(void *handle);
} CascadeIqDecoderApi;

/*
 * The plugin descriptor: static, immutable, returned by the entry point.
 *
 * LAYOUT RULE: structSize and abiVersion are the first two fields, in that
 * order, and MUST NEVER MOVE in any future ABI version. They are the only
 * fields the host may read before it has established that it understands the
 * layout, so they are the fixed point the whole compatibility check stands
 * on. Everything after them is fair game to change (with a version bump).
 *
 * Version 2 is what that rule is FOR: the struct grew a trailing member and
 * the two frozen fields at the front are what let the host detect a
 * version-1 descriptor safely, without reading a single byte whose meaning
 * depends on the layout it has not yet confirmed.
 */
/*
 * CASCADE_CAP_IMAGE_DECODER - a decoder whose output is a picture.
 *
 * Added in version 3, and the reason the image types above exist. SSTV,
 * Meteor-M LRPT, HRPT and the GOES products all end in a bitmap, and the
 * text-out shape could not express that at all.
 *
 * `inputKind` says what stream this wants: CASCADE_INPUT_AUDIO for
 * demodulated audio (SSTV) or CASCADE_INPUT_IQ for complex baseband (LRPT).
 * One table serves both because everything after the input differs not at all
 * - the host feeds one buffer and polls for pictures either way.
 *
 * poll_text is still here, and is not optional: a decoder that is receiving
 * but has produced no picture yet must be able to say so ("VIS 60, 320x256,
 * 34% received"), or a slow mode is indistinguishable from a broken one.
 *
 * EVERY function pointer here must be non-NULL, and none of them may throw.
 */
#define CASCADE_INPUT_AUDIO 1u
#define CASCADE_INPUT_IQ 2u

/* ==========================================================================
 * CASCADE_CAP_TRACK_SOURCE - things at a place, drawn on the host's map.
 *
 * Deliberately ONE type for aircraft, ships, stations and satellites. They
 * differ in almost nothing that a map cares about: an identifier, a position,
 * how fast it is going and which way, and how long ago it was heard. Giving
 * each its own capability would have meant four near-identical tables and four
 * renderers, and a user who wants aircraft and ships on one map would have got
 * two maps.
 *
 * Fixed-size character arrays rather than pointers, and the host COPIES what
 * it is given. Tracks are small, there are hundreds at most, and the
 * alternative - a borrow with a release call, as the image API needs - would
 * put a lifetime contract around data that is cheaper to copy than to reason
 * about. The image API borrows because a frame is megabytes; a track is bytes.
 * ==========================================================================
 */

#define CASCADE_TRACK_ID_CHARS 24
#define CASCADE_TRACK_LABEL_CHARS 40

/* What the thing is. The host uses it to pick a symbol and a colour, and
 * nothing else - an unknown kind draws as a plain dot rather than being
 * rejected, so a future kind needs no ABI change here either. */
#define CASCADE_TRACK_UNKNOWN 0u
#define CASCADE_TRACK_AIRCRAFT 1u
#define CASCADE_TRACK_VESSEL 2u
#define CASCADE_TRACK_STATION 3u   /* fixed: an APRS digipeater, a base */
#define CASCADE_TRACK_SATELLITE 4u

/* Optional per-track hints. */
#define CASCADE_TRACK_FLAG_EMERGENCY 0x00000001u
#define CASCADE_TRACK_FLAG_SELECTED 0x00000002u
/* latDeg/lonDeg are NaN; the source hears this target but cannot place it yet; a host lists it and must not draw it (FoxSDR 0.99.75). */
#define CASCADE_TRACK_FLAG_NO_POSITION 0x00000004u
/* latDeg/lonDeg are an ESTIMATE: the last fix carried forward along the last known course at the last
 * known speed; ageMs still says how old that last fix is. A host that set
 * CASCADE_STATE_HOLDS_ESTIMATED_TRACKS keeps such a track for 180 s and draws and lists it as an estimate
 * (FoxSDR 0.99.78). */
#define CASCADE_TRACK_FLAG_ESTIMATED 0x00000008u

/*
 * WHAT KIND OF AIRCRAFT, carried in five bits of `flags` rather than in a
 * field of its own.
 *
 * WHY NOT A FIELD. CascadeTrack has no structSize. It is an ARRAY the host
 * allocates and the plugin writes into, so a new member would move every field
 * after it and every plugin built against the older header would write its
 * altitude into the host's course. `flags` had thirty unused bits; this costs
 * five of them and no existing plugin can notice, because a plugin that never
 * sets them reports zero and zero is exactly "not stated".
 *
 * WHY A VOCABULARY AND NOT THE WIRE FORMAT. ADS-B carries this as a three-bit
 * field whose meaning depends on which of three type codes framed it - the
 * same three bits mean "glider" under one and "light aeroplane" under another.
 * Translating in the plugin, which already speaks that protocol, keeps 1090 MHz
 * bit layouts out of the host's renderer and lets some future source describe a
 * helicopter without first having to impersonate a Mode S transponder.
 *
 * WHAT THE HOST DOES WITH IT: picks a silhouette, and nothing else. It does
 * not affect colour, which already carries altitude and age, and it never
 * affects whether a target is drawn. An UNRECOGNISED value draws the generic
 * aircraft, so a plugin may report a category newer than the host without
 * asking what version the host is - the same forgiveness CASCADE_TRACK_UNKNOWN
 * gets, for the same reason.
 *
 * Meaningful only when kind == CASCADE_TRACK_AIRCRAFT. The bits are ignored
 * for every other kind and must be left zero there.
 */
#define CASCADE_TRACK_CATEGORY_SHIFT 8u
#define CASCADE_TRACK_CATEGORY_MASK 0x00001F00u
#define CASCADE_TRACK_CATEGORY(flags) \
    (((flags) & CASCADE_TRACK_CATEGORY_MASK) >> CASCADE_TRACK_CATEGORY_SHIFT)
#define CASCADE_TRACK_WITH_CATEGORY(cat) \
    ((((uint32_t)(cat)) << CASCADE_TRACK_CATEGORY_SHIFT) & CASCADE_TRACK_CATEGORY_MASK)

/* The weight bands are the ones the air carries, not ICAO's wake-turbulence
 * letters, and the two do not agree - ICAO "Medium" spans both MEDIUM1 and
 * MEDIUM2 here. Kept as broadcast so nothing is lost in translation; a host
 * that wants the coarser grouping can do it, and one that does not cannot
 * recover what was merged. */
#define CASCADE_AIRCRAFT_NONE 0u          /* not stated - generic silhouette  */
#define CASCADE_AIRCRAFT_LIGHT 1u         /* under 7 t                        */
#define CASCADE_AIRCRAFT_MEDIUM1 2u       /* 7 t to 34 t                      */
#define CASCADE_AIRCRAFT_MEDIUM2 3u       /* 34 t to 136 t                    */
#define CASCADE_AIRCRAFT_HIGH_VORTEX 4u   /* heavy wake for its weight        */
#define CASCADE_AIRCRAFT_HEAVY 5u         /* over 136 t                       */
#define CASCADE_AIRCRAFT_HIGH_PERF 6u     /* over 5 g and over 400 kt         */
#define CASCADE_AIRCRAFT_ROTORCRAFT 7u
#define CASCADE_AIRCRAFT_GLIDER 8u        /* glider or sailplane              */
#define CASCADE_AIRCRAFT_LIGHTER_THAN_AIR 9u
#define CASCADE_AIRCRAFT_PARACHUTIST 10u
#define CASCADE_AIRCRAFT_ULTRALIGHT 11u   /* also hang-glider and paraglider  */
#define CASCADE_AIRCRAFT_UAV 12u          /* unmanned                         */
#define CASCADE_AIRCRAFT_SPACE 13u        /* space or transatmospheric        */
#define CASCADE_AIRCRAFT_SURFACE_EMERGENCY 14u /* on the ground, not flying   */
#define CASCADE_AIRCRAFT_SURFACE_SERVICE 15u
#define CASCADE_AIRCRAFT_GROUND_OBSTRUCTION 16u
#define CASCADE_AIRCRAFT_CATEGORY_COUNT 17u

typedef struct CascadeTrack {
    /* Stable across updates - it is how the host knows this is the same thing
     * moving rather than a new thing appearing. An ICAO address, an MMSI, a
     * callsign, a NORAD number. Non-empty, NUL-terminated. */
    char id[CASCADE_TRACK_ID_CHARS];

    /* What to draw beside it. May be empty, in which case the host shows the
     * id - a target with no label must never render as an unlabelled dot the
     * user cannot identify. NUL-terminated. */
    char label[CASCADE_TRACK_LABEL_CHARS];

    double latDeg;  /* -90..90   */
    double lonDeg;  /* -180..180 */

    /* Metres above mean sea level. NaN when the source does not report it -
     * NOT 0, which is a real altitude and would put every ship at sea level
     * by accident and every aircraft with unknown altitude on the ground. */
    double altM;

    /* Degrees true, 0..360, and metres per second. NaN when unknown, for the
     * same reason: 0 is a real course and a real speed. */
    double courseDeg;
    double speedMps;

    /* Milliseconds since this track was last UPDATED by the plugin. The host
     * fades and eventually drops stale targets, and it cannot compute this
     * itself - only the plugin knows when it last actually heard from the
     * thing, as opposed to when it last happened to be polled. */
    uint64_t ageMs;

    uint32_t kind;   /* CASCADE_TRACK_* */
    uint32_t flags;  /* CASCADE_TRACK_FLAG_* */
} CascadeTrack;

/*
 * A polyline: a satellite's ground track, an aircraft's trail, a footprint
 * circle. Separate from CascadeTrack because a path is a shape rather than a
 * position, and squeezing one into the other would have meant either a
 * pointer inside CascadeTrack (a lifetime contract) or one track per vertex
 * (hundreds of phantom targets on the map).
 */
#define CASCADE_PATH_FLAG_CLOSED 0x00000001u /* join last vertex to first */
#define CASCADE_PATH_FLAG_DASHED 0x00000002u

typedef struct CascadePathPoint {
    double latDeg;
    double lonDeg;
} CascadePathPoint;

typedef struct CascadePath {
    char id[CASCADE_TRACK_ID_CHARS];
    uint32_t kind;   /* CASCADE_TRACK_*, so a path can be coloured like its owner */
    uint32_t flags;  /* CASCADE_PATH_FLAG_* */
    /* Vertices, owned by the PLUGIN and valid until the next poll_paths call
     * or destroy - whichever comes first. A path can be hundreds of points
     * (a full orbit), which is the one place in this API where copying every
     * poll would be wasteful enough to matter. */
    const CascadePathPoint *points;
    uint32_t count;
} CascadePath;

typedef struct CascadeTrackSourceApi {
    uint32_t structSize;

    /* Creates the source. Takes no rate: a track source is not fed a signal.
     * Something that decodes AND plots declares both capabilities and gets two
     * instances, which is deliberate - the decoder half is real-time and the
     * plotting half is not, and they should not share a lifetime. */
    void *(*create)(void);

    /* Fills up to `cap` tracks and returns how many were written, or negative
     * on permanent failure. Called from the GUI thread at frame rate, so it
     * must be cheap and must not block - it is a read of state the plugin has
     * already computed, never the place to compute it. */
    int32_t (*poll_tracks)(void *handle, CascadeTrack *out, uint32_t cap);

    /* Same contract for polylines. MAY BE NULL - most sources have no paths -
     * and the host checks before calling. */
    int32_t (*poll_paths)(void *handle, CascadePath *out, uint32_t cap);

    void (*destroy)(void *handle);
} CascadeTrackSourceApi;

/* ---------------------------------------------------------------------------
 * CASCADE_CAP_TRACK_EXTRA (FoxSDR 0.99.121) - more facts about the tracks a
 * track source gave: how fast the aircraft is climbing or descending, and
 * what its autopilot is set to.
 *
 * WHY A COMPANION CAPABILITY AND NOT A NEW FUNCTION AT THE END OF
 * CascadeTrackSourceApi. The "append and find by struct size" route is the
 * header's rule for the host's table (CASCADE_HOST_HAS), where the host is the
 * one that reads the size. This table is the PLUGIN's, and every host up to
 * 0.99.120 refuses a track-source table whose structSize is not exactly the
 * size it was built with (TrackSourceStructSizeMismatch): a plugin that
 * appended a function there would stop loading on every host in use. A new
 * capability bit is the other additive route the header names: a host that has
 * never heard of the bit ignores it (ABI 3), and the plugin loads as before.
 *
 * It is a COMPANION, like CASCADE_CAP_TRACK_PHOTO to CASCADE_CAP_TRACK_INFO: the
 * table has no create or destroy, and the host calls it on the SAME handle the
 * track source's create() returned. Declaring this bit without
 * CASCADE_CAP_TRACK_SOURCE is refused at load. A plugin without the bit
 * publishes the same tracks it always did and its rows show empty cells in the
 * columns that need these values; a host without the bit never calls it.
 *
 * GENERAL ON PURPOSE. Any track source may fill it (a ship's rate of turn would
 * be one more member, added with a new bit when someone needs it; this struct
 * does not grow). Today: vertical rate, selected altitude and selected heading.
 *
 * EVERY VALUE IS "NOT KNOWN" UNTIL THE PLUGIN SAYS OTHERWISE. NaN for a number
 * and CASCADE_TRACK_EXTRA_AGE_UNKNOWN for an age, never 0, because 0 is a level
 * aircraft, a due-north heading and sea level. The host fills every entry that
 * way before the call.
 *
 * AGES. Each value carries how many milliseconds ago it was last HEARD (not
 * polled), because the three come from different messages at different rates
 * and the track's own ageMs says nothing about them. The host shows a value
 * only while it is younger than CASCADE_TRACK_EXTRA_FRESH_MS.
 * ------------------------------------------------------------------------- */
#define CASCADE_TRACK_EXTRA_AGE_UNKNOWN 0xFFFFFFFFu
#define CASCADE_TRACK_EXTRA_FRESH_MS 60000u /* a value older than this is not shown */

/* CascadeTrackExtra::flags: where the vertical rate came from. Aircraft send either
 * (ADS-B velocity message, source bit); neither bit set = not stated. */
#define CASCADE_TRACK_EXTRA_RATE_BAROMETRIC 0x00000001u /* rate of change of barometric altitude */
#define CASCADE_TRACK_EXTRA_RATE_GEOMETRIC 0x00000002u  /* rate of change of geometric (GNSS) height */

typedef struct CascadeTrackExtra {
    /* Which track: the id poll_tracks gave it. Non-empty, NUL-terminated. An id the
     * track source did not publish in the same poll is ignored. */
    char id[CASCADE_TRACK_ID_CHARS];

    /* Metres per second, positive = climbing, negative = descending. NaN = not known. */
    double verticalRateMps;
    /* What the autopilot or flight management system is set to. Altitude in metres
     * (the altitude the crew dials in is a barometric one, as an ADS-B source's
     * CascadeTrack::altM is) and heading in degrees 0..360 AS THE AIRCRAFT STATES
     * IT, which for an autopilot heading is normally magnetic: the host shows the
     * number and does not turn it into a true bearing. NaN = not known. */
    double selectedAltM;
    double selectedHeadingDeg;

    /* Milliseconds since each value above was last heard, or CASCADE_TRACK_EXTRA_AGE_UNKNOWN. */
    uint32_t verticalRateAgeMs;
    uint32_t selectedAltAgeMs;
    uint32_t selectedHeadingAgeMs;

    uint32_t flags; /* CASCADE_TRACK_EXTRA_* */
} CascadeTrackExtra;

typedef struct CascadeTrackExtraApi {
    /* sizeof(CascadeTrackExtraApi) as the PLUGIN compiled it. Checked. */
    uint32_t structSize;

    /* Called right after poll_tracks, from the same thread and on the same handle.
     * `out` holds `cap` entries the host has filled with "not known"; the plugin
     * writes the entries it has something to say about, from the front, and returns
     * how many (0 = nothing), or negative on permanent failure. Like poll_tracks it
     * is a read of state already computed, must be cheap and must not block. */
    int32_t (*poll_extras)(void *handle, CascadeTrackExtra *out, uint32_t cap);
} CascadeTrackExtraApi;

/* ==========================================================================
 * CASCADE_CAP_PANEL - a window of the plugin's own, drawn by the host.
 *
 * The plugin describes WHAT to show; the host decides how. That boundary is
 * the point. The alternatives were to hand plugins the host's ImGui context -
 * which welds every plugin to one exact ImGui build, the precise class of
 * coupling ABI 3 exists to end - or to let plugins open real OS windows, which
 * means every plugin ships a GUI stack, runs its own event loop, and can take
 * the display down with it.
 *
 * The cost is that a plugin cannot draw anything the host has no widget for.
 * That is accepted: a pass table, a status readout and a progress bar covers
 * what these plugins actually need, and a genuinely novel visual can come
 * later as another capability without disturbing this one.
 * ==========================================================================
 */

#define CASCADE_PANEL_TITLE_CHARS 40
#define CASCADE_PANEL_MAX_COLUMNS 8
#define CASCADE_PANEL_CELL_CHARS 32

/* Row kinds. An unknown kind is skipped, not refused. */
#define CASCADE_ROW_CELLS 0u      /* a table row: cells[0..columns-1] */
#define CASCADE_ROW_HEADING 1u    /* cells[0] as a section heading */
#define CASCADE_ROW_SEPARATOR 2u  /* a rule; cells ignored */

/* Per-row emphasis. Advisory - the host may render these however it likes. */
#define CASCADE_ROW_FLAG_GOOD 0x00000001u
#define CASCADE_ROW_FLAG_WARN 0x00000002u
#define CASCADE_ROW_FLAG_MUTED 0x00000004u
/* A row the user can PRESS (hosts from 0.99.77; an older host draws it as text). The host
 * delivers the press through poll_command with the command id packed in bits 8..15, exactly as
 * a plate key would, so the id must have been registered with add_command (1..255 here). WHY
 * NOT A FIELD: CascadePanelRow has no structSize - the host allocates the array and the plugin
 * writes it - so the id rides in `flags`, as CascadeTrack's category does. A host that draws
 * pressable rows sets CASCADE_STATE_ROW_KEYS; a plugin may show "press to choose" wording only
 * when it sees that bit. */
#define CASCADE_ROW_FLAG_KEY 0x00000008u
#define CASCADE_ROW_KEY_ID_SHIFT 8u
#define CASCADE_ROW_KEY_ID_MASK 0x0000FF00u
#define CASCADE_ROW_KEY_ID(flags) (((flags) & CASCADE_ROW_KEY_ID_MASK) >> CASCADE_ROW_KEY_ID_SHIFT)
#define CASCADE_ROW_KEY_FLAGS(id) \
    (CASCADE_ROW_FLAG_KEY | (((uint32_t)(id) << CASCADE_ROW_KEY_ID_SHIFT) & CASCADE_ROW_KEY_ID_MASK))
/* THE ROW THE PLUGIN HAS CHOSEN (hosts from 0.99.118; an older host ignores the bit): drawn in the table's
 * own selected look - a background of its own, so it is told apart from WARN, GOOD and MUTED, which
 * colour the text. It takes the row's look over those three; the row is a key or not exactly as before.
 * Only a table row (CASCADE_ROW_CELLS). The plugin decides which rows carry it - the host keeps no
 * selection of its own. A host that draws it sets CASCADE_STATE_SELECTED_ROWS, so a plugin can drop the
 * mark of its own it used on older hosts only when it sees that bit. */
#define CASCADE_ROW_FLAG_SELECTED 0x00000010u

typedef struct CascadePanelRow {
    uint32_t kind;
    uint32_t flags;
    char cells[CASCADE_PANEL_MAX_COLUMNS][CASCADE_PANEL_CELL_CHARS];
} CascadePanelRow;

typedef struct CascadePanelApi {
    uint32_t structSize;

    /* Window title, e.g. "Satellite passes". Static storage, non-NULL. */
    const char *title;

    void *(*create)(void);

    /* Number of columns, 1..CASCADE_PANEL_MAX_COLUMNS, and their headings.
     * Called after create() - the host builds the table once instead of
     * rediscovering it every frame - and again only when the plugin says they
     * changed (CascadeHostApi::panel_columns_changed, hosts from 0.99.118).
     * `headings` is filled by the plugin. */
    uint32_t (*columns)(void *handle,
                        char headings[CASCADE_PANEL_MAX_COLUMNS][CASCADE_PANEL_CELL_CHARS]);

    /* Fills up to `cap` rows, returns how many, negative on permanent
     * failure. GUI thread, at frame rate: cheap, non-blocking, no I/O. */
    int32_t (*poll_rows)(void *handle, CascadePanelRow *out, uint32_t cap);

    void (*destroy)(void *handle);
} CascadePanelApi;

/* ==========================================================================
 * CASCADE_CAP_INSTRUMENT - a window drawn as a piece of equipment.
 *
 * The "genuinely novel visual" the PANEL section said could come later, and
 * it comes the same way: the plugin describes WHAT is being shown and the host
 * decides how it looks, so no plugin is welded to an ImGui build and none
 * ships a GUI stack. The difference from a panel is that the host has a
 * drawing for each KIND - a pager's liquid-crystal face for a paging decoder,
 * a fax machine's paper well for radiofax, a cockpit course indicator for a
 * VOR - and the plugin fills in the numbers and words that face shows.
 *
 * THE SLOT MAP IS THE CONTRACT. Each kind below says which `values[i]` and
 * `text[i]` it reads and what they mean, exactly as a real instrument's rear
 * panel says which pin is which. A plugin that fills a slot the kind does not
 * read wastes nothing; a host that reads a slot the plugin did not fill sees a
 * zero or an empty string and draws "no reading", never a made-up figure. The
 * optional row feed (`columns`/`poll_rows`, the panel contract verbatim) is
 * the instrument's memory - a pager's stored messages, a fax machine's log -
 * and the host draws it beneath the face.
 *
 * `seq` ADVANCES ON EVERY NEW EVENT, and that is how a face knows to ring:
 * the host compares it with the last one it drew, so a lamp lights and a
 * message reads "NEW" for exactly the events the plugin says are new, without
 * the plugin having to know when the window was last looked at.
 *
 * A host older than this section IGNORES the bit (that rule is in the loader,
 * and it is why ABI 3 need not bump): the plugin still decodes, still prints,
 * and only the instrument window is absent.
 * ==========================================================================
 */

#define CASCADE_INSTRUMENT_TITLE_CHARS 40
#define CASCADE_INSTRUMENT_VALUES 8
#define CASCADE_INSTRUMENT_TEXTS 8
#define CASCADE_INSTRUMENT_TEXT_CHARS 64

/* Kinds. A host draws the ones it knows and a plain readout for any other, so
 * a plugin may declare a kind newer than its host and still be seen. */
#define CASCADE_INSTRUMENT_GENERIC 0u /* text/value readout, no particular face */
/* PAGER: a 1990s alphanumeric pager.
 *   text[0] latest message   text[1] capcode/address   text[2] time (HH:MM)
 *   text[3] kind (ALPHA/NUMERIC/TONE)   values[0] unread count
 *   rows: message memory, newest first. */
#define CASCADE_INSTRUMENT_PAGER 1u
/* TELEPRINTER: a message printer feeding paper.
 *   text[0] station/registration   text[1] flight or call   text[2] label
 *   text[3] mode   text[4] block or sequence   values[0] messages printed
 *   rows: the paper, oldest first, one row per printed line. */
#define CASCADE_INSTRUMENT_TELEPRINTER 2u
/* TONE_ALERT: a two-tone alerting receiver.
 *   values[0] tone A Hz   values[1] tone B Hz   values[2] A seconds
 *   values[3] B seconds   text[0] code   text[1] table and group
 *   text[2] MATCHED / UNMATCHED   flags ALERT while the alert is held
 *   rows: the call log, newest first. */
#define CASCADE_INSTRUMENT_TONE_ALERT 3u
/* NAV_BEARING: a VOR course indicator.
 *   values[0] bearing degrees (0..360, the radial FROM the station)
 *   values[1] confidence 0..1
 *   values[2] reference level 0..1   values[3] variable level 0..1
 *   text[0] ident letters   flags LOCK while a bearing is valid.
 * "Level" had no scale, which left the two of them undrawable beside the
 * confidence they explain: they are the strengths of the two 30 Hz signals the
 * bearing is the phase difference of, each normalised 0..1 against its own
 * neighbourhood, so all three sit on one scale and a zero is a slot nobody
 * filled. */
#define CASCADE_INSTRUMENT_NAV_BEARING 4u
/* FAX: a radiofax machine. Drawn around the plugin's IMAGE when it has one.
 *   values[0] IOC   values[1] lines per minute   values[2] lines received
 *   values[3] tuning offset Hz   text[0] phase (IDLE/START/PHASING/PICTURE/STOP)
 *   flags LOCK while phased. */
#define CASCADE_INSTRUMENT_FAX 5u
/* BEACON: a distress-beacon receiver.
 *   text[0] the 15 hexadecimal character beacon identity
 *   text[1] country   text[2] protocol   text[3] position, or how it is absent
 *   values[0] CARRIER ERROR in Hz: the measured carrier minus the frequency the
 *             beacon is assigned, so it is signed and its meaningful reading is
 *             zero (the host draws it on a centre-zero meter). An offset from
 *             the receiver's own centre would be a different number, and is not
 *             what this slot carries.
 *   values[1] age of the newest burst in seconds, as at the moment of the poll
 *   flags ALERT while a burst is fresh   rows: burst log, newest first. */
#define CASCADE_INSTRUMENT_BEACON 6u
/* METER: a utility meter's display.
 *   text[0] meter id   text[1] commodity (ELECTRIC/GAS/WATER)
 *   values[0] reading - the register, a whole count, neither scaled nor
 *     rounded by the plugin
 *   values[1] tamper bits - bits 0..1 the physical tamper counter, bits 2..3
 *     the encoder one, each 0..3; zero means "no tamper reported". A meter
 *     that has not been heard is reported by poll_state returning 0, not by a
 *     zero here, so that "no tamper" and "not measured" stay different claims.
 *   rows: every meter heard, newest first - the roster, and the useful half of
 *     this instrument, because a neighbourhood has dozens of meters and only
 *     one of them can be on the face at a time. */
#define CASCADE_INSTRUMENT_METER 7u
/* WEATHER_CONSOLE: a home weather station's base unit.
 *   values[0..2] temperature C, channels 1..3   values[3..5] humidity %
 *   values[6] channel mask (bit n-1 = channel n has a reading)
 *   values[7] low-battery mask   text[0..2] sensor model per channel
 *   A channel OUTSIDE the mask has no reading at all and is drawn blank -
 *   the dashes a real console shows for a sensor it has not heard - never
 *   as 0.0 C. A channel INSIDE it always has a temperature; a humidity of
 *   zero there means that sensor does not measure humidity, not 0% RH.
 *   rows: readings log, newest first. */
#define CASCADE_INSTRUMENT_WEATHER_CONSOLE 8u
/* COUNTER (0.99.121): a bench frequency counter with nine digit tubes. A plugin fills a value slot ONLY for a reading it
 * has; a slot it did not fill (zero) is drawn as dashes, never as a zero. With LOCK clear the tubes are blank.
 *   values[0] frequency in Hz (the tubes: nine digits, ten above 1 GHz)
 *   values[1] fit precision in Hz, one sigma, the phase fit ONLY (it does not include the radio's clock error)
 *   values[2] scatter between readings in Hz, the standard deviation (0 until the third reading)
 *   values[3] carrier to noise in dB   values[4] level in dBFS   values[5] drift in Hz per second (signed)
 *   values[6] the radio-clock tolerance the user STATED, in ppm (0 = none stated; the face then says so, because
 *             one ppm is hundreds of hertz at VHF)
 *   values[7] gate time in seconds
 *   text[0]   why there is no reading ("" while there is one): the words the plugin's own table says
 *   flags LOCK while a reading is held and valid   seq advances on every new reading
 *   rows: optional memory (the plugin's quantities table), drawn beneath the face. */
#define CASCADE_INSTRUMENT_COUNTER 9u
/* RADIO (0.99.121): a digital radio (DAB / DAB+). Drawn around the plugin's own IMAGE (the slideshow) when it has one.
 *   text[0] station (the service now playing)   text[1] the dynamic label (scrolling text), at most 63 bytes
 *   text[2] mode, "DAB" or "DAB+"   text[3] block (Band III block name, e.g. "12B")   text[4] ensemble name
 *   FOR HOSTS FROM 0.99.122 (additive; an older host ignores them, "" = not known):
 *   text[5] the song's title      text[6] the artist
 *   text[7] the rest of the dynamic label after what text[1] holds, cut at a code point. The host joins text[1] and
 *             text[7] with nothing between them.
 *   values[0] bit rate in kbit/s of that service (0 = none selected)
 *   values[1] signal-to-noise ratio in dB while locked (the face engraves 0 to 30 dB onto its bars: an engraving,
 *             not a measurement)
 *   values[2] 1 while the PLUGIN'S OWN SOUND is being played by the host ("has the sound"), else 0. The face never
 *             says "muted" for it.
 *   values[3] the received LEVEL in dBFS, measured from the raw samples before any lock (0 = not measured). It is
 *             power, not an SNR: the face draws it as the signal meter (-70 to -10 dBFS over twenty segments, an
 *             engraving) and prints it, searching or locked. A host older than 0.99.121 ignores it.
 *   flags LOCK while the ensemble is locked   seq advances when the station or the text changes
 *   rows: the ensemble's service list, beneath the face. */
#define CASCADE_INSTRUMENT_RADIO 10u
/* MORSE (0.99.121): a paper-tape Morse sounder. The host draws the tape's dots and dashes from text[0] itself (the
 * International Morse table; a character not in it is drawn as its letter alone).
 *   text[0] the last decoded text, the tail of it, at most 63 bytes ("" while the plugin hides it)
 *   text[1] the callsign heard most recently ("" when none, or hidden)
 *   values[0] speed in words per minute (0 = not read yet)
 *   values[1] signal-to-noise ratio in dB, meaningful ONLY while LOCK is set
 *   flags LOCK while a keyed signal is present (or held, as the plugin holds its last over)
 *   seq advances on every newly decoded word or over. */
#define CASCADE_INSTRUMENT_MORSE 11u
/* STRIP_CHART (0.99.121): a paper strip-chart recorder, up to four pens. THE HOST KEEPS THE HISTORY: the plugin hands
 * only the CURRENT numbers; the host samples them against its own clock into a bounded trace (one hour at most),
 * clears it when the plugin stops or the carrier set changes, and judges a STEP (a move of 3 dB or more over five
 * minutes) from that trace.
 *   text[0..3]   the name of pen n (carrier n): a pen with an empty name is not drawn
 *   values[0..3] level in dBFS of pen n (0 = no reading for it yet; the scale is uncalibrated: a step means
 *                something, the number does not)
 *   values[4..7] signal-to-noise ratio in dB of pen n (0 = not measured)
 *   rows: optional memory (the plugin's own table), drawn beneath the face. */
#define CASCADE_INSTRUMENT_STRIP_CHART 12u

/* State flags. */
#define CASCADE_INSTRUMENT_FLAG_ALERT 0x00000001u /* something is ringing */
#define CASCADE_INSTRUMENT_FLAG_LOCK 0x00000002u  /* a signal is present and locked */
#define CASCADE_INSTRUMENT_FLAG_LOW_BATT 0x00000004u

typedef struct CascadeInstrumentState {
    /* sizeof(CascadeInstrumentState) as the HOST filled it in before the call,
     * so a plugin can tell what it is filling. */
    uint32_t structSize;
    uint32_t flags;
    /* Advances on every new event (message, burst, reading, page). Never
     * decreases within an instance's lifetime. */
    uint32_t seq;
    uint32_t reserved;
    double values[CASCADE_INSTRUMENT_VALUES];
    char text[CASCADE_INSTRUMENT_TEXTS][CASCADE_INSTRUMENT_TEXT_CHARS];
} CascadeInstrumentState;

typedef struct CascadeInstrumentApi {
    uint32_t structSize;

    /* Window title, e.g. "Pager". Static storage, non-NULL. */
    const char *title;

    /* One of CASCADE_INSTRUMENT_*. Fixed for the plugin's lifetime. */
    uint32_t kind;

    void *(*create)(void);

    /* Fills `out` (the host has set structSize and zeroed the rest). Returns 1
     * when the state is meaningful, 0 when the instrument has nothing yet,
     * negative on permanent failure. GUI thread, at frame rate: cheap,
     * non-blocking, no I/O. */
    int32_t (*poll_state)(void *handle, CascadeInstrumentState *out);

    /* The memory beneath the face, exactly the panel contract. Both may be
     * NULL together (no memory); if one is set both must be. */
    uint32_t (*columns)(void *handle,
                        char headings[CASCADE_PANEL_MAX_COLUMNS][CASCADE_PANEL_CELL_CHARS]);
    int32_t (*poll_rows)(void *handle, CascadePanelRow *out, uint32_t cap);

    void (*destroy)(void *handle);
} CascadeInstrumentApi;

/* ==========================================================================
 * CASCADE_CAP_AUDIO_OUT - the plugin plays sound through the host.
 *
 * Every other output capability hands the host something to LOOK at. A digital
 * broadcast decoder's output is sound and nothing else: DAB/DAB+ decodes an
 * OFDM ensemble to PCM, and with no way to hand that PCM over, the best it
 * could do was write a WAV file while the speakers played the hiss an analog
 * demodulator makes of a digital carrier. This bit is the missing path.
 *
 * THERE IS NO create() OR destroy() HERE, AND THAT IS THE DESIGN. This
 * capability is not a thing of its own; it RIDES ON the decoder instance the
 * plugin already has. The `handle` passed to pull() and active() is the handle
 * the host got from the plugin's own decoder create(), so the decode and the
 * sound it produces are one object with one lifetime. A plugin declaring
 * AUDIO_OUT and no decoder capability therefore provides nothing the host can
 * drive - there is no instance to pull from - and is refused for the same
 * reason a preset-only plugin is.
 *
 * WHICH handle, for a plugin that declares several decoder capabilities: the
 * host uses the FIRST instance it created for that plugin, in the fixed order
 * CASCADE_CAP_DECODER, CASCADE_CAP_IQ_DECODER, CASCADE_CAP_IMAGE_DECODER. A
 * plugin that wants no ambiguity should declare one. (DAB declares only the
 * I/Q decoder, so its case is not ambiguous at all.)
 *
 * THREADING, and it is the same promise the decoder tables make. pull() and
 * active() are called from the host's real-time audio thread - THE SAME thread
 * that calls process() and poll_text() on that handle, serialised with them and
 * never concurrent with them. So the ABI's "one owner at a time" rule is intact
 * and the plugin needs no lock of its own between decode and playback. The
 * real-time rules are intact too, and they are not advisory: no blocking lock,
 * no allocation, no file or network I/O, no logging, no throw. A decoder that
 * produces PCM in bursts (DAB's audio superframe is 120 ms of it at once)
 * should buffer that in a preallocated ring and let pull() read it out.
 *
 * WHAT THE HOST DOES WITH IT. While exactly one instance says it is active, its
 * audio REPLACES the demodulated audio at the speakers - the receiver is in a
 * raw mode under a digital decoder anyway, and mixing the two would mean the
 * hiss the decoder exists to replace playing under the programme. When none is
 * active the demodulated audio returns. Two active at once: the FIRST in load
 * order wins and the second is told so once, in the log, rather than the two of
 * them fighting for the speaker with the winner decided by timing.
 *
 * The host resamples to its own output rate when sampleRateHz differs from it,
 * mixes 1 channel up to 2 or 2 down to 1 as its device needs, and crossfades
 * over a few milliseconds at each takeover so the changeover is not a click.
 * The user's volume dial and mute lamp apply exactly as they do to the
 * receiver's own audio - a plugin cannot play over a muted receiver, and does
 * not get its own volume control to be surprised by.
 *
 * The host does NOT put this audio through its AGC, squelch, notch, auto-notch
 * or noise reduction. Those exist to make a noisy analog channel comfortable;
 * this is finished PCM from an error-corrected digital stream, and every one of
 * them would only damage it.
 *
 * EVERY function pointer here must be non-NULL, and none of them may throw.
 * ==========================================================================
 */
typedef struct CascadeAudioOutApi {
    /* sizeof(CascadeAudioOutApi) as the PLUGIN compiled it. Checked.
     * (Four bytes of padding follow `channels` on every 64-bit target, before
     * the first function pointer; the host never reads them.) */
    uint32_t structSize;

    /*
     * The rate the PLUGIN's PCM is at, in Hz - 48000 for DAB and DAB+. The
     * host resamples to whatever its output device is running at. Must be in
     * [CASCADE_AUDIO_RATE_MIN_HZ, CASCADE_AUDIO_RATE_MAX_HZ]; unlike the
     * decoder tables, 0 is NOT allowed and is refused at load time. "Any rate"
     * is a meaningful thing for a consumer of samples to say and a meaningless
     * thing for a producer of them: the host cannot resample a stream whose
     * rate nobody will state, and guessing is how a broadcast plays back at
     * the wrong pitch.
     */
    uint32_t sampleRateHz;

    /* 1 for mono or 2 for interleaved stereo (L,R,L,R...). Anything else is
     * refused at load time. Fixed for the plugin's lifetime: a service change
     * that alters the channel count must be presented as the plugin's
     * declared layout, upmixed by the plugin if need be, because the host
     * builds its conversion once at create() and not per block. */
    uint32_t channels;

    /*
     * Fills `interleaved` with up to `frames` frames of PCM (that is
     * frames * channels floats), nominally in [-1, +1] but not hard-clipped,
     * and returns:
     *     > 0  that many FRAMES were written, at the front of the buffer
     *     = 0  nothing available right now - the host plays silence for the
     *          gap, counts it, and asks again on the next block. Not an error:
     *          a decoder that has just lost the signal is expected to say this
     *     < 0  this plugin has STOPPED producing audio for good. The host ends
     *          the takeover, returns the speakers to the demodulated audio and
     *          never calls pull() on this instance again
     * Writing fewer than `frames` is legal and is treated exactly as the gap
     * above, for the shortfall only. Never write more than `frames`.
     *
     * Real-time thread: see THREADING above. Must be cheap - it is called once
     * per audio block, for ever, whenever this plugin is playing.
     */
    int32_t (*pull)(void *handle, float *interleaved, size_t frames);

    /*
     * Non-zero while the plugin WANTS the speakers. A DAB decoder says so once
     * a service is selected and decoding, and stops saying so when the user
     * deselects it or the ensemble is lost. Polled once per audio block on the
     * same thread as pull(), so it must be a read of state the plugin has
     * already decided and never the place to decide it.
     *
     * The host asks this of every audio-out instance every block, including
     * ones it is not pulling from, because that is how a plugin gets the
     * speakers back after the one holding them lets go.
     */
    int32_t (*active)(void *handle);
} CascadeAudioOutApi;

/* ==========================================================================
 * CASCADE_CAP_TX_AUDIO - the plugin hands the host AUDIO TO TRANSMIT.
 *
 * (Host API level 2, FoxSDR 0.99.74.)
 *
 * Every other output capability produces something to look at or listen to.
 * This one produces something that leaves the machine as RADIO FREQUENCY, and
 * the whole design is the opposite of convenient on purpose: a data-mode
 * plugin (a packet TNC, a Winlink-compatible link) needs to key a radio and
 * send audio, and nothing else a plugin can do puts a signal on the air. So it
 * is never the plugin that decides to transmit. The plugin says it WANTS to
 * (active()); the HOST decides, against a list of conditions that the operator
 * - a person at this machine - controls and that all have to hold at once.
 *
 * Rides on the first decoder instance like CASCADE_CAP_AUDIO_OUT (no
 * create/destroy). The `handle` passed to pull() and active() is the handle the
 * host got from the plugin's own decoder create(), in the fixed order
 * CASCADE_CAP_DECODER, CASCADE_CAP_IQ_DECODER, CASCADE_CAP_IMAGE_DECODER, so the
 * modem that decodes and the modem that transmits are one object with one
 * lifetime. A plugin declaring TX_AUDIO with none of the three decoder
 * capabilities has no instance to pull from and is refused at load, with that
 * reason (a plugin that also declares AUDIO_OUT shares the one handle).
 *
 * pull(): called on the real-time audio thread, never concurrently with
 * process/pull/active of the same handle; returns frames written (<= frames),
 * 0 = nothing to send now (the host sends silence and keeps the key only while
 * active() says so), <0 = stopped for good.
 * active(): non-zero while the plugin wants the transmitter keyed.
 *
 * The HOST keys only when ALL of: the plugin holds the TRANSMIT grant (per
 * plugin, off by default, offered on the plugin's plate after it first asks,
 * like SETTINGS), the operator's arming window on the TRANSMIT page is open
 * (ARM n minutes, auto-disarm, never restored from config), the TRANSMIT page
 * is live and tick() fresh, active() non-zero. The host unkeys on: active()
 * zero, pull() < 0, the arming window closing, the page closing, a device
 * fault, the grant being withdrawn, or 60 s of continuous key (the latch cap);
 * the plugin learns the state through get_state flags. The plugin never chooses
 * frequency, power or mode; the host modulates pull()'s audio with the page's
 * mode (NFM with pre-emphasis OFF for data) and power. No host before this one
 * offers the table (older hosts ignore the bit).
 *
 * WHAT "ASKS" MEANS, because the grant is offered only to a plugin that has
 * asked: active() has returned non-zero at least once. The host polls active()
 * of every TX_AUDIO instance once per audio block, granted or not, exactly as
 * it does for AUDIO_OUT - so a plugin that has never wanted the transmitter has
 * no key on its plate, and a control that grants nothing anyone reads is never
 * drawn. Polling costs the plugin nothing and puts nothing on the air.
 *
 * WHEN pull() IS CALLED. Only while the host has KEYED the transmitter for this
 * plugin, never before: a plugin that has not been keyed is never asked for
 * audio, so it cannot send anything ahead of the key. Each call asks for
 * the shortfall of a 100 ms lead (at most 4800 frames at once) and the host
 * reads the audio out of a 1 s ring on its own transmit thread, so the audio is
 * on the air up to about 100 ms after pull() returned it. If the plugin has no
 * audio at a given instant, 0 is the right answer: the host sends silence and
 * the key stays down only while active() says so.
 *
 * ENDING A TRANSMISSION. When active() reads zero the host stops asking for
 * audio and lets what pull() already returned play out - at most the 100 ms
 * above - and then opens the key, so a plugin that drops active() right after
 * its last sample still gets that sample on the air. EVERY OTHER REASON TO
 * UNKEY IS IMMEDIATE and discards what was queued: the arming window closing,
 * the page closing, a fault, the grant being withdrawn, the 60 s cap, pull()
 * returning a negative number. The transmitter ramps its carrier down over a
 * few milliseconds on every one of them; none of them waits for the plugin.
 *
 * THE 60 SECOND CAP is the latch's own (core/transmitter.hpp): one continuous
 * key is never longer than a minute, whatever the plugin wants. When it fires
 * the arming window closes with it, so a plugin that holds active() high for ever
 * cannot simply key again; the operator has to arm it again. A modem whose
 * frames are seconds long never comes near it.
 *
 * ONE PLUGIN AT A TIME. Exactly one plugin may hold the transmitter: the first
 * in load order that is granted and has active() non-zero. A second one gets no
 * pull() and is told through its plate, and is never silently interleaved.
 *
 * WHAT THE HOST DOES WITH THE AUDIO. Mono, 48000 Hz, float, nominally in
 * [-1, +1]. The host replaces a NaN or an infinity with silence and clamps to
 * +/-1 before the modulator sees it. The mode (the TRANSMIT page's, or NFM with
 * pre-emphasis off when the operator has ticked DATA (flat), which is the
 * default for a plugin) and the transmit power are the OPERATOR'S; the
 * frequency is the page's frequency. A plugin that wants a different one can
 * tell the user in its own words, and cannot make it so. This host takes 48000
 * Hz and one channel only: any other rate or channel count is refused at load,
 * and so is a non-zero `flags` (reserved).
 *
 * WHAT THE PLUGIN IS TOLD, through get_state's flags: CASCADE_STATE_TX_GRANTED
 * while it holds the grant, CASCADE_STATE_TX_ARMED while the operator's arming
 * window is open, CASCADE_STATE_TRANSMITTING while the transmitter is keyed
 * for it. The last two are set only for a client that declared this capability.
 * They are read from a snapshot the host publishes once a frame, so a plugin
 * sees a change within about one frame (~16 ms) and not instantly.
 *
 * REAL-TIME RULES, the same as every other table: no blocking lock, no
 * allocation, no file or network I/O, no logging, no throw, inside pull() or
 * active(). EVERY function pointer here must be non-NULL.
 * ==========================================================================
 */
typedef struct CascadeTxAudioApi {
    uint32_t structSize;   /* sizeof(CascadeTxAudioApi) as the PLUGIN compiled it */
    uint32_t sampleRateHz; /* the rate pull() delivers; this host takes 48000 only */
    uint32_t channels;     /* 1 */
    uint32_t flags;        /* 0 */
    int32_t (*pull)(void *handle, float *mono, size_t frames);
    int32_t (*active)(void *handle);
} CascadeTxAudioApi;

/* ==========================================================================
 * CASCADE_CAP_AUDIO_PROCESSOR - the plugin TRANSFORMS the receiver's audio.
 *
 * (Host API level 1, FoxSDR 0.99.31.)
 *
 * AUDIO_OUT above REPLACES what the speakers play; this one sits IN the chain
 * and changes it. A voice-band filter, a spectral de-hisser, a CTCSS notch, a
 * compressor, a meter that also rides the level: each of them wants the audio
 * the user is listening to, and wants to hand back a modified version of it
 * rather than a different programme.
 *
 * WHERE IT SITS, and why there. After the host's own ear-facing processing
 * (AGC, squelch, the notch, the auto-notch and the noise reduction) and
 * BEFORE the volume, the mute, the audio recorder, the web stream and the
 * sound device - so everything the user can observe of the audio is the
 * processed audio, and the lamp, the recorder and the speakers can never
 * disagree about what is playing. Deliberately AFTER the point the decoder
 * plugins are fed: a processor exists to make audio pleasant to a person, and
 * a decoder that measures must never be handed a signal a third party chose
 * to reshape. And BEFORE a plugin's own AUDIO_OUT takeover and the patch
 * page's audio: those are finished programmes, not the demodulated channel.
 *
 * THE STREAM. 32-bit float, interleaved, `channels` per frame, at `rateHz`.
 * The host passes 48000 Hz and 2 channels today - the rate and the shape of
 * its own audio chain at that point - and a plugin must honour whatever
 * create() is told rather than assume those numbers. The block is modified
 * IN PLACE and must come back the same length: a processor with look-ahead
 * carries its own delay line. Samples are nominally [-1, +1] and not
 * hard-clipped. The host replaces any NaN or infinity a processor returns
 * with silence and counts it, because one non-finite sample reaching a sound
 * device can silence it until the stream is reopened.
 *
 * SEVERAL PROCESSORS run in plugin LOAD ORDER (sorted file name), each fed
 * the previous one's output. A STOPPED plugin gets no instance, which is the
 * bypass switch: stop the plugin and the chain is exactly what it was.
 *
 * THREADING - the decoder tables' rules exactly. create() and destroy() come
 * from the host's control thread; process() from the real-time audio thread,
 * never concurrently with itself, and it must not block, allocate, perform I/O
 * or throw. A rate or channel change is a destroy() and a fresh create(), not
 * a call into a live instance.
 *
 * A HOST OLDER THAN LEVEL 1 IGNORES THE BIT (unknown capability bits are
 * ignored, not refused - see the capability comment), so a plugin that
 * processes AND decodes still decodes there; a plugin that ONLY processes is
 * refused there as "built for a newer version of FoxSDR", which is true.
 *
 * EVERY function pointer here must be non-NULL, `title` must be non-empty, and
 * none of them may throw.
 * ==========================================================================
 */
typedef struct CascadeAudioProcessorApi {
    /* sizeof(CascadeAudioProcessorApi) as the PLUGIN compiled it. Checked. */
    uint32_t structSize;

    /* Reserved, must be 0. */
    uint32_t flags;

    /* What the processor is called where the host lists it, e.g. "Voice
     * filter". Static storage, non-NULL, non-empty. */
    const char *title;

    /* One instance for audio at `rateHz` with `channels` interleaved channels.
     * NULL on failure (the host then leaves the chain untouched). */
    void *(*create)(uint32_t rateHz, uint32_t channels);

    /* Transforms `frames` frames (frames * channels floats) IN PLACE. The
     * pointer is borrowed for the call. Real-time thread. */
    void (*process)(void *handle, float *interleaved, size_t frames);

    /* Destroys an instance. Called once, after the last process(). */
    void (*destroy)(void *handle);
} CascadeAudioProcessorApi;

/* ==========================================================================
 * CASCADE_CAP_HOST_CLIENT - the only capability that points the other way.
 *
 * Everything else is the plugin producing something. This one lets a plugin
 * ASK THE HOST for things: what the receiver is doing, what the time is, and -
 * the reason it exists - to please retune. A satellite tracker that cannot
 * Doppler-correct is not a satellite tracker.
 *
 * THE SAFETY RULE, because a plugin that can move the VFO can also fight the
 * user for it: a tune request is a REQUEST. The host refuses unless the user
 * has explicitly given that plugin control, and may refuse at any time for any
 * reason. request_tune returns 0 when it was honoured and a negative
 * CASCADE_TUNE_* code when it was not, so a plugin can tell "you are not
 * allowed" from "that frequency is out of range" and say something useful
 * instead of silently failing to track.
 * ==========================================================================
 */

#define CASCADE_TUNE_OK 0
#define CASCADE_TUNE_DENIED (-1)     /* the user has not granted control */
#define CASCADE_TUNE_OUT_OF_RANGE (-2)
#define CASCADE_TUNE_NO_DEVICE (-3)
#define CASCADE_TUNE_FAILED (-4)     /* the device refused or errored */

/*
 * request_tune IS A REQUEST THE HOST ACCEPTS, NOT A TUNE IT HAS DONE (FoxSDR, the
 * pump move's step P3; this paragraph is APPENDED to the text above, which still
 * describes the errors exactly). CASCADE_TUNE_OK (0) now means ACCEPTED: the host has
 * checked the grant, the range and that a radio is open, and has QUEUED the retune.
 * It is applied by the host's receiver control at its next pass - within about
 * 16 ms, never inside the call - after checking the grant again, so a grant
 * revoked, or a plugin stopped, between the call and the pass stops the retune
 * silently. Read centre_hz() (or the level-1 state's centreHz and tuneSeq) to see it
 * land. One request per plugin is held: a second call before the first is applied
 * REPLACES it (the newest frequency is the one that matters), so a corrector that
 * asks once a second - a satellite tracker's Doppler tracking - is unaffected, and
 * one that asks every frame cannot fill anything. The refusals are unchanged and
 * are answered at once, in the call: DENIED, OUT_OF_RANGE, NO_DEVICE and FAILED. A
 * host older than this answered OK only after the receiver had been retuned, on the
 * calling thread; apiLevel does not distinguish the two (a plugin must not rely on
 * the retune having happened when the call returns, which it could not have relied on
 * for set_frequency either).
 */

/* ==========================================================================
 * HOST API LEVEL 1 (FoxSDR 0.99.31) - the whole receiver, through one table.
 * ==========================================================================
 *
 * Up to here CascadeHostApi offered four functions: where the receiver is,
 * what it samples at, a request to move it, and the time. Everything else a
 * plugin might reasonably want - the mode, the bandwidth, the gains, whether
 * the receiver is even running, somewhere to keep its own settings, a way to
 * tell the user something, a mark on the spectrum - it could not have at all.
 * Level 1 adds all of that, to the SAME table, in a way designed so that
 * nothing has to change shape again when the next thing is added.
 *
 * ---------------------------------------------------------------------------
 * VERSIONING: STILL ABI 3, AND WHY NOT ABI 4
 * ---------------------------------------------------------------------------
 *
 * Two routes were open. ABI 4, with the host also accepting 3, would have
 * meant two descriptor dialects in the loader for ever and a flag day for the
 * catalogue (every published plugin rebuilt and republished to get anything
 * new) - the exact cost ABI 3 was restructured to stop paying. And nothing
 * here NEEDS it: the descriptor does not change, no existing table changes,
 * and no existing function changes meaning.
 *
 * So this stays ABI 3, and grows in the two ways ABI 3 already provides:
 *
 *   1. CascadeHostApi GROWS AT THE END. `structSize` has been its first field
 *      since it existed, and it is now the table's version: the host sets it
 *      to sizeof(CascadeHostApi) as the HOST compiled it, and a plugin may
 *      touch a member only if structSize covers it. That is what
 *      CASCADE_HOST_HAS() below checks, and it is what makes BOTH directions
 *      work with no negotiation:
 *        - an OLD plugin (built before level 1) on this host reads the first
 *          four functions at the offsets they have always had and never looks
 *          further. It cannot tell the table grew. Proven against every
 *          published plugin binary by tests/test_plugin_abi3_compat.cpp.
 *        - a NEW plugin on an OLD host sees structSize == 48 (64-bit), so
 *          CASCADE_HOST_HAS(host, get_state) is false and it degrades: it
 *          keeps decoding and simply does not offer what needs the newer
 *          host. Nothing it built against is called on a host that lacks it.
 *      MEMBERS ARE ONLY EVER APPENDED. Never reordered, never removed, never
 *      retyped. A function that turns out wrong is left in place, documented
 *      as superseded, and its replacement appended.
 *   2. NEW PLUGIN-SIDE FACILITIES ARE NEW CAPABILITY BITS, exactly as every
 *      bit above 0x04 was. Level 1 adds one, CASCADE_CAP_AUDIO_PROCESSOR.
 *
 * `apiLevel` then names WHICH GENERATION of the table's SEMANTICS a host
 * implements (this header: CASCADE_HOST_API_LEVEL), for the rare question
 * structSize cannot answer ("does this host also honour X in Y"). And
 * `knownCapabilities` is the host's CASCADE_CAP_ALL_KNOWN, so a plugin can
 * find out whether a capability it declares will be used here.
 *
 * ---------------------------------------------------------------------------
 * THREADING - the contract for every level-1 function
 * ---------------------------------------------------------------------------
 *
 * EVERY level-1 function may be called from ANY thread - the GUI thread, the
 * real-time DSP thread inside process(), a plugin's own worker - except
 * settings_get and settings_set, which refuse the real-time thread (below).
 * What makes that true, and what it costs:
 *
 *   - NOTHING IS APPLIED ON THE CALLER'S THREAD. Every set_* call is VALIDATED
 *     and PERMISSION-CHECKED immediately and its answer returned at once, and
 *     the change itself is queued and applied by the host's GUI thread at the
 *     start of its next frame - the same thread, the same code and the same
 *     clamping a click on the window or a request from the web API goes
 *     through. CASCADE_API_OK therefore means "accepted and queued", not
 *     "done": read the result back with get_state, whose sequence counters
 *     move when it lands (normally within one frame, ~16 ms).
 *   - READS NEVER WAIT. get_state, get_gain, get_sample_rates and
 *     get_stream_info read a snapshot the GUI thread publishes each frame
 *     through a sequence lock, with no mutex at all, so the real-time thread
 *     can call them freely. A read that happens to overlap a publish retries
 *     a bounded number of times and, in the rare case it still overlaps,
 *     answers CASCADE_API_BUSY rather than wait: ask again next block.
 *   - EVERYTHING ELSE takes a host-internal lock held only for a bounded copy
 *     of host data - never across a call into any plugin, never across I/O -
 *     so no call can make the DSP or GUI thread wait on plugin work. The
 *     queued paths (controls, log lines, command invocations) are fixed-size
 *     rings: a call never allocates, and a full ring answers CASCADE_API_BUSY
 *     rather than growing.
 *   - NO CALLBACKS. The host never calls plugin code to deliver a level-1
 *     event; the plugin asks (get_state's counters, poll_command). A callback
 *     would have to run on SOME host thread, holding SOME host state, into
 *     code that may be mid-unload - which is how the Survey Engine shutdown
 *     crash happened with the four functions this table started with. A
 *     polled counter cannot call into an unloaded module.
 *
 * AFTER UNLOAD. Every call made through a table the host has shut down (the
 * plugin was stopped, its module is being unloaded, the host is exiting)
 * answers CASCADE_API_DETACHED and does nothing. Strings a plugin passes in
 * are COPIED before the call returns, so nothing the host keeps can point
 * into an unloaded image.
 *
 * ---------------------------------------------------------------------------
 * PERMISSION - three grants, all per plugin, all off by default
 * ---------------------------------------------------------------------------
 *
 *   TUNE (the grant request_tune has always needed; the user's "GRANT
 *   RECEIVER CONTROL" key): set_frequency, set_vfo_offset.
 *   SETTINGS (new, a separate "GRANT RADIO SETTINGS" key): set_mode,
 *   set_bandwidth, set_squelch, set_sample_rate, set_gain, set_device_agc,
 *   set_running, set_volume, set_muted.
 *   TRANSMIT (host API level 2, a separate "GRANT TRANSMIT" key): the right to
 *   hand the host audio to transmit through CASCADE_CAP_TX_AUDIO. It is not a
 *   function of this table and it is not enough on its own - the operator's
 *   arming window on the TRANSMIT page has to be open too, and the host decides
 *   the frequency, the power and the mode.
 *
 * They are separate so that a grant a user gave a satellite tracker to follow
 * Doppler keeps meaning exactly that and nothing more. A refused call answers
 * CASCADE_API_DENIED, and the host offers the SETTINGS key only to a plugin
 * that has asked at least once (and the TRANSMIT key only to one whose active()
 * has been non-zero at least once). A STOPPED plugin is refused everything.
 * Reads, the settings store, log lines, markers and commands need no grant:
 * none of them can change what the receiver does.
 *
 * WHAT THE HOST DOES NOT OFFER, deliberately: no file access, no network
 * access, no device enumeration or opening, no drawing surface. A plugin that
 * needs a file or a socket uses its own; routing them through the host would
 * only launder them.
 *
 * LEVEL 2 (FoxSDR 0.99.74) added CASCADE_CAP_TX_AUDIO and the three TX state
 * flags, and nothing to this table: CascadeHostApi is byte-for-byte what level
 * 1 had, so a level-1 plugin on this host and a level-2 plugin on a level-1
 * host (which ignores the bit) both keep working. `apiLevel` is how a plugin
 * learns the host will honour the new capability's semantics; the bit in
 * `knownCapabilities` is the same answer for the one capability.
 */
#define CASCADE_HOST_API_LEVEL 2u

/* True when the host table `host` covers member `m` - i.e. the host that
 * filled it was built with that member. Use it before touching ANY member
 * after unix_time_ms. */
#define CASCADE_HOST_COVERS(host, m)                                           \
    ((host) != NULL &&                                                         \
     (host)->structSize >= (uint32_t)(offsetof(CascadeHostApi, m) + sizeof((host)->m)))

/* True when the host table provides FUNCTION `fn`: covered AND non-NULL. A
 * level-1 host fills every function it covers; NULL is reserved for a future
 * host that deliberately does not implement one on some platform. */
#define CASCADE_HOST_HAS(host, fn) (CASCADE_HOST_COVERS(host, fn) && (host)->fn != NULL)

/*
 * Answers of every level-1 function. The first four have the SAME values as
 * CASCADE_TUNE_*, so code that already understands request_tune understands
 * these.
 */
#define CASCADE_API_OK 0
#define CASCADE_API_DENIED (-1)       /* no grant, or the plugin is stopped */
#define CASCADE_API_OUT_OF_RANGE (-2) /* a value outside what the host accepts */
#define CASCADE_API_NO_DEVICE (-3)    /* needs an open radio and there is none */
#define CASCADE_API_FAILED (-4)       /* the host could not do it */
#define CASCADE_API_BAD_ARGUMENT (-5) /* NULL, NaN, a malformed struct or key */
#define CASCADE_API_UNSUPPORTED (-6)  /* this host or radio has no such thing */
#define CASCADE_API_BUSY (-7)         /* a bounded queue is full; try later */
#define CASCADE_API_DETACHED (-8)     /* this table has been shut down */
#define CASCADE_API_NOT_FOUND (-9)    /* no such settings key / marker / command */
#define CASCADE_API_LIMIT (-10)       /* a per-plugin quota is full */
#define CASCADE_API_WRONG_THREAD (-11)/* not allowed on the real-time thread */

/* --- In/out structs ---------------------------------------------------------
 *
 * Every struct below starts with `structSize`, set by the PLUGIN to sizeof()
 * as IT compiled it. The host reads or writes only the first
 * min(its own sizeof, structSize) bytes and, for a struct it FILLS, writes the
 * number it filled back into structSize. So each struct can grow at the end
 * later, like the table does, without an old plugin or an old host reading
 * past what the other allocated. A structSize smaller than the level-1 size is
 * CASCADE_API_BAD_ARGUMENT. */

/* CascadeReceiverState::flags. */
#define CASCADE_STATE_RUNNING 0x00000001u        /* the receiver is streaming */
#define CASCADE_STATE_DEVICE_OPEN 0x00000002u    /* a radio (not the generator) */
#define CASCADE_STATE_MUTED 0x00000004u          /* the user's mute is on */
#define CASCADE_STATE_DEVICE_AGC 0x00000008u     /* the radio's own AGC is on */
#define CASCADE_STATE_AGC_SUPPORTED 0x00000010u  /* ...and it has one */
#define CASCADE_STATE_SQUELCH_OPEN 0x00000020u   /* signalDb > squelchDb */
#define CASCADE_STATE_STEREO 0x00000040u         /* WFM stereo pilot in use */
#define CASCADE_STATE_TUNE_GRANTED 0x00000100u   /* THIS plugin may tune */
#define CASCADE_STATE_SETTINGS_GRANTED 0x00000200u /* THIS plugin may set */
#define CASCADE_STATE_STOPPED 0x00000400u        /* THIS plugin is stopped */
#define CASCADE_STATE_LOCATOR_KNOWN 0x00000800u  /* receiverLocator is valid for
                                                   * THIS client - see
                                                   * CASCADE_CAP_RECEIVER_LOCATOR */
#define CASCADE_STATE_TX_GRANTED 0x00001000u     /* THIS plugin may send transmit audio */
#define CASCADE_STATE_TX_ARMED 0x00002000u       /* the operator's arming window is open */
#define CASCADE_STATE_TRANSMITTING 0x00004000u   /* the transmitter is keyed now */
/* the host understands CASCADE_TRACK_FLAG_NO_POSITION and lists such tracks; a plugin may publish them only when it sees this bit. */
#define CASCADE_STATE_LISTS_UNPLACED_TRACKS 0x00008000u
/* The host draws a panel row that carries CASCADE_ROW_FLAG_KEY as a key and delivers its press
 * (hosts from 0.99.77). Set in every CascadeReceiverState the host fills, with no grant. */
#define CASCADE_STATE_ROW_KEYS 0x00010000u
/* the host understands CASCADE_TRACK_FLAG_ESTIMATED and keeps such a track up to 180 s after its last fix;
 * a plugin may publish estimated positions only when it sees this bit (hosts from 0.99.78). */
#define CASCADE_STATE_HOLDS_ESTIMATED_TRACKS 0x00020000u
#define CASCADE_STATE_IMAGE_INPUT 0x00040000u /* image clicks delivered in native pixels */
/* the host draws a table row that carries CASCADE_ROW_FLAG_SELECTED in its selected look (hosts from 0.99.118). */
#define CASCADE_STATE_SELECTED_ROWS 0x00080000u

#define CASCADE_DEVICE_NAME_CHARS 64
#define CASCADE_LOCATOR_CHARS 8 /* 6-char Maidenhead grid + NUL + 1 spare */

/*
 * Everything a plugin can read about the receiver, in one consistent copy.
 *
 * CHANGE NOTIFICATION IS A COUNTER, NOT A CALLBACK (see THREADING above for
 * why). `seq` advances whenever anything below except the two measurements
 * (signalDb, sMeter) changes, and the four group counters say WHICH: a plugin
 * that cares only about tuning keeps the last tuneSeq it saw and compares.
 * Counters never go backwards within a host session and start above zero, so
 * a plugin may use 0 as "never read".
 */
typedef struct CascadeReceiverState {
    uint32_t structSize;
    uint32_t flags;             /* CASCADE_STATE_* */
    uint64_t seq;               /* any change below */
    uint64_t tuneSeq;           /* centreHz, vfoOffsetHz */
    uint64_t modeSeq;           /* demodMode, bandwidthHz, squelchDb */
    uint64_t deviceSeq;         /* the radio, its rate, gains, AGC, running */
    uint64_t audioSeq;          /* volume, mute */
    double centreHz;            /* the radio's centre frequency (DC) */
    double vfoOffsetHz;         /* the tuned channel's offset from centre */
    double tunedHz;             /* centreHz + vfoOffsetHz: what is heard */
    double sampleRateHz;        /* the active source's rate - the signal
                                 * generator's when no radio is open (see
                                 * CASCADE_STATE_DEVICE_OPEN) */
    double bandwidthHz;         /* the tuned channel's width */
    double squelchDb;           /* threshold, on signalDb's scale */
    double volume;              /* 0..1, the user's volume dial */
    double signalDb;            /* channel power, dB full scale - measured */
    double sMeter;              /* 0..1: the host's S-meter bar, which maps
                                 * signalDb over [-120, 0] dB. The host has no
                                 * calibrated dBm scale, so there are no
                                 * S-units: this IS the meter the user sees. */
    uint32_t demodMode;         /* CASCADE_DEMOD_* (never UNCHANGED) */
    uint32_t gainCount;         /* stages get_gain can describe, 0..16 */
    char deviceName[CASCADE_DEVICE_NAME_CHARS]; /* "Signal generator" when no
                                 * radio is open; NUL-terminated UTF-8 */

    /* APPENDED, FoxSDR 0.99.43 - see the struct-growth note above this type.
     * An OLD plugin's smaller CascadeReceiverState never reaches this field:
     * the host writes only min(its own sizeof, out->structSize) bytes, so an
     * old plugin's read stops exactly where its own struct ends and it is
     * never touched. A NEW plugin that ALSO declared CASCADE_CAP_RECEIVER_
     * LOCATOR sees it whenever the app has a receiver position - GPS, "Set RX
     * here", or a typed position - as a 6-character Maidenhead grid,
     * NUL-terminated. Empty, and CASCADE_STATE_LOCATOR_KNOWN clear, for a
     * plugin that did not declare that bit (whatever the position is) or when
     * no position is set: never a stale, a guessed, or an unasked-for value. */
    char receiverLocator[CASCADE_LOCATOR_CHARS];
} CascadeReceiverState;

/* A gain stage of the open radio, as its driver describes it. */
#define CASCADE_GAIN_NAME_CHARS 32
#define CASCADE_GAIN_UNIT_DB 0u     /* minDb..currentDb are decibels */
#define CASCADE_GAIN_UNIT_STEPS 1u  /* ...the hardware's own steps (Airspy) */
typedef struct CascadeGainInfo {
    uint32_t structSize;
    uint32_t unit;              /* CASCADE_GAIN_UNIT_* */
    char name[CASCADE_GAIN_NAME_CHARS]; /* pass this to set_gain verbatim */
    double minDb;
    double maxDb;
    double stepDb;
    double currentDb;           /* the READBACK, not the last request */
} CascadeGainInfo;

/*
 * The receiver's streams, as the plugin taps are fed them. What a decoder
 * cannot work out from inside process(): WHEN its samples were, and whether
 * the stream it is counting is still the one it started counting.
 *
 * AN EPOCH IS ONE UNBROKEN STREAM. It advances whenever the host rebuilds the
 * decoder instances - a sample-rate change, a source change, a rescan, the
 * patch page taking the radio - which is exactly when a decoder is destroyed
 * and created again. Within an epoch the frame counters count every sample
 * handed to the taps, with no gaps, from epochStartUnixMs; so sample n of the
 * I/Q tap was captured at about epochStartUnixMs + 1000 * n / iqRateHz.
 * "About": the host clock is read when the epoch starts, and USB buffering
 * puts the true capture time some milliseconds earlier.
 *
 * DESCRIBES THE RECEIVER'S CHAIN. A decoder instance the patch page created is
 * fed from its own radio at the rate its create() was told; these counters do
 * not describe that stream.
 */
typedef struct CascadeStreamInfo {
    uint32_t structSize;
    uint32_t flags;             /* reserved, 0 */
    uint64_t epoch;             /* starts at 1; +1 per rebuild */
    int64_t epochStartUnixMs;   /* host clock when this epoch began */
    double iqRateHz;            /* the raw I/Q tap (CASCADE_CAP_IQ_DECODER) */
    double audioRateHz;         /* the audio tap, before per-decoder resampling */
    double outputRateHz;        /* the speakers' rate (and a processor's) */
    uint64_t iqFrames;          /* complex samples handed to the I/Q tap */
    uint64_t audioFrames;       /* samples handed to the audio tap */
    uint64_t outputFrames;      /* frames produced for the speakers */
} CascadeStreamInfo;

/*
 * A mark a plugin puts on the spectrum and the waterfall: a frequency it is
 * watching, a channel it found, the band it is surveying. The host draws it in
 * the plugin's colour with the label beside it, and never lets a plugin's
 * marks cover the user's own tuning controls or block a click.
 */
#define CASCADE_MARKER_POINT 0u     /* a line at freqHz */
#define CASCADE_MARKER_SPAN 1u      /* a shaded band freqHz .. freqHz+widthHz */
#define CASCADE_MARKER_FLAG_DASHED 0x00000001u
#define CASCADE_MARKER_FLAG_SPECTRUM_ONLY 0x00000002u /* not on the waterfall */
/* ---- A hint for the host's schedule: "this will be worth recording" (timed recordings, appended after host API level 2; no grant) ----------
 * A plugin that can PREDICT something - the satellites plugin's next passes - tells the host when and where, and the USER decides: the host lists the hints
 * and records one only when the user picks it (docs/API.md 6.23). A hint changes nothing by itself. At most CASCADE_MAX_SCHEDULE_HINTS_PER_PLUGIN per plugin,
 * replaced by id, forgotten when the plugin stops or unloads (the marker contract). All times are Unix milliseconds, UTC; demodMode is a CASCADE_DEMOD_*. */
#define CASCADE_SCHEDULE_LABEL_CHARS 32
#define CASCADE_MAX_SCHEDULE_HINTS_PER_PLUGIN 16u
#define CASCADE_SCHEDULE_HINT_PASS 1u /* a satellite pass: aosUnixMs..losUnixMs with a peak elevation */
typedef struct CascadeScheduleHint {
    uint32_t structSize;   /* sizeof(CascadeScheduleHint) as the plugin compiled it */
    uint32_t id;           /* the plugin's own number; the same id replaces */
    uint32_t kind;         /* CASCADE_SCHEDULE_HINT_* */
    uint32_t demodMode;    /* CASCADE_DEMOD_* to tune to; 0 = leave the mode alone */
    int64_t aosUnixMs;     /* when it starts (acquisition of signal) */
    int64_t losUnixMs;     /* when it ends (loss of signal): after aosUnixMs, at most 24 h later */
    double maxElDeg;       /* the highest elevation of a pass, degrees 0..90 (0 when not a pass) */
    double freqHz;         /* the frequency to tune to; above 0 and below 6 GHz */
    double bandwidthHz;    /* 0 = leave the bandwidth alone */
    char label[CASCADE_SCHEDULE_LABEL_CHARS];       /* "NOAA 19", "METEOR-M2 4"; UTF-8 */
    char decoderName[CASCADE_SCHEDULE_LABEL_CHARS]; /* the plugin the user would want started with it, "" none (informational: the host does not start it) */
} CascadeScheduleHint;

/* ---- Recorder (appended after host API level 2; wiring lane C): check CASCADE_HOST_HAS(host, recorder_start). ----------------------------------
 * A plugin asks the host to start and stop an AUDIO take of the radio it runs on - the demodulated audio, as the user's own Record key makes - under a LABEL
 * the plugin names ("tg-1234", "ch16"), for example one take per talkgroup. It is a request, like set_mode: it needs the SETTINGS grant the user gives the
 * plugin (CASCADE_API_DENIED without it), it is queued and applied by the host's next pass (CASCADE_API_OK means ACCEPTED, not started), and the host
 * refuses a start while the radio is already recording (a take the user started is never taken over, and a plugin can stop only a take it started). The file
 * goes to the recordings folder named with the label first. A plugin that is stopped, unloaded or detached has its take ended by the host. */
#define CASCADE_OPEN_URL_CHARS 201 /* wiring lane C: an address of at most 200 bytes, plus the terminator */
#define CASCADE_RECORDER_LABEL_CHARS 33 /* the longest label is 32 bytes of [A-Za-z0-9._-], plus the terminator */

/* ---- Which radio, and a fault report (appended after host API level 2; engine fixes 7): check CASCADE_HOST_HAS(host, radio_index) / report_fault. ----
 * report_fault's `kind`: what happened to a program the plugin runs beside itself (a companion). The host files it as an anonymous issue report; NOTHING else
 * crosses the call - no name, no path, no message. */
#define CASCADE_FAULT_CRASH 1u   /* the companion ended by itself, unexpectedly */
#define CASCADE_FAULT_STALL 2u   /* the companion stopped answering and was stopped by the plugin */
#define CASCADE_FAULT_BREAK 3u   /* the companion's link to the plugin broke (a pipe, a socket, a file that changed under it) */
#define CASCADE_FAULT_GAVE_UP 4u /* the plugin stopped restarting the companion */
#define CASCADE_FAULT_COUNT_MAX 1000000u /* the largest `count` one call may carry */

/* ---- Decode events (appended after host API level 2; engine wiring W2, brief item 13 "AD3"): check CASCADE_HOST_HAS(host, post_event). ----------
 * A plugin POSTS a structured event (a decoded message, an alert, a position) and READS the events other plugins posted - and, as events of kind "text",
 * every decoder line the host drained. The host keeps the newest CASCADE_EVENT_RING of them in one ring in memory (never written to disk by the host);
 * each carries a sequence number from 1 that is never reused, so a reader asks for "everything after the last one I saw". An event of a plugin that sets
 * CASCADE_FLAG_PRIVATE_DATA is stamped CASCADE_EVENT_FLAG_PRIVATE and is delivered ONLY to that plugin (and to the host's own windows): another plugin never
 * reads it, so a logbook or an alert plugin cannot receive identifiers a private plugin keeps to itself. */
#define CASCADE_EVENT_RING 1024u
#define CASCADE_EVENT_PLUGIN_CHARS 48
#define CASCADE_EVENT_KIND_CHARS 24
#define CASCADE_EVENT_TEXT_CHARS 192
#define CASCADE_EVENT_KIND_TEXT "text" /* the host's own kind: a decoder line, posted by the host on the plugin's behalf */
#define CASCADE_EVENT_FLAG_PRIVATE 0x00000001u /* stamped by the host; ignored on post */
typedef struct CascadeEvent {
    uint32_t structSize;    /* sizeof(CascadeEvent) as the caller compiled it */
    uint32_t flags;         /* CASCADE_EVENT_FLAG_*; ignored on post */
    uint64_t seq;           /* assigned by the host, from 1; ignored on post */
    int64_t unixMs;         /* when it was posted, host clock (UTC ms); ignored on post */
    double frequencyHz;     /* the tuned frequency it is about, 0 = none; a finite number, 0 .. 6 GHz */
    char plugin[CASCADE_EVENT_PLUGIN_CHARS]; /* the posting plugin's name, written by the host; ignored on post */
    char kind[CASCADE_EVENT_KIND_CHARS];     /* a short lower-case word the plugin chooses: [a-z0-9._-], 1 to 23 bytes ("message", "alert", "position") */
    char text[CASCADE_EVENT_TEXT_CHARS];     /* UTF-8; control characters become spaces; cut at 191 bytes on a whole character */
} CascadeEvent;

#define CASCADE_MARKER_LABEL_CHARS 32
/* Marks one plugin may have set at once. 256 from FoxSDR 0.99.109 (it was 64: a survey, a scanner or an aircraft-and-ship overlay has more than 64 things to
 * mark). A plugin built against the old header still works - it simply never asks for more than 64; a plugin built against this one on an OLDER host gets
 * LIMIT at that host's own quota, which it must treat as the end of its marks, not as an error. The host publishes the number in fact.plugin.markerLimit. */
#define CASCADE_MAX_MARKERS_PER_PLUGIN 256u
#define CASCADE_MARKER_CREDIT_CHARS 48 /* wiring lane C: the longest credit is 47 bytes */
typedef struct CascadeMarker {
    uint32_t structSize;
    uint32_t id;                /* the plugin's own; setting an id REPLACES */
    uint32_t kind;              /* CASCADE_MARKER_POINT or _SPAN */
    uint32_t flags;             /* CASCADE_MARKER_FLAG_* */
    double freqHz;              /* absolute RF, > 0 */
    double widthHz;             /* SPAN: > 0 and <= 1e10; POINT: ignored */
    uint32_t colourRgba;        /* 0xRRGGBBAA; 0 = the host's plugin colour */
    uint32_t reserved;          /* 0 */
    char label[CASCADE_MARKER_LABEL_CHARS]; /* may be empty; UTF-8 */
    /* Appended (wiring lane C, 0.99.109): the credit a data source asks for ("Data provided by HamQTH.com"), shown with the mark; may be empty; UTF-8,
     * NUL-terminated. A plugin built before this field passes the smaller structSize: the host takes it and the credit is empty. A host older than this
     * ignores bytes it does not know: the plugin still works there, without the credit. */
    char credit[CASCADE_MARKER_CREDIT_CHARS];
} CascadeMarker;

/* The settings store. Keys: 1..63 bytes of [A-Za-z0-9._-]. Values: UTF-8
 * text, at most CASCADE_SETTING_VALUE_BYTES - 1 bytes, no NUL. */
#define CASCADE_SETTING_KEY_CHARS 64
#define CASCADE_SETTING_VALUE_BYTES 4096u
#define CASCADE_MAX_SETTINGS_PER_PLUGIN 64u

/* Log levels. */
#define CASCADE_LOG_DEBUG 0u   /* dropped by this host - keep it in your build */
#define CASCADE_LOG_INFO 1u    /* a line in the decoder output */
#define CASCADE_LOG_WARN 2u    /* ...and the notice on the plugin's plate */
#define CASCADE_LOG_ERROR 3u   /* ...likewise, drawn as an alarm */
#define CASCADE_LOG_TEXT_BYTES 512u /* longer text is cut at a code point */

/* Commands: keys the host draws on the plugin's plate in Fitted modules, and the keys its panel rows press.
 * TWO LIMITS. A plugin may have CASCADE_MAX_PLATE_COMMANDS_PER_PLUGIN commands that are keys on the plate (16 from 0.99.77; a host before that
 * refuses the ninth add_command with CASCADE_API_LIMIT, so register the keys you can live without last, or only when
 * CASCADE_STATE_ROW_KEYS is set) and CASCADE_MAX_COMMANDS_PER_PLUGIN commands in all (64 from 0.99.122, 16 before): the ones past the plate's
 * are for panel rows, marked CASCADE_COMMAND_FLAG_ROW_ONLY. A command counts as a plate key until it is marked, so add one and mark it
 * before adding the next, while the plate has a place free. Register until CASCADE_API_LIMIT and use what you got: the limit is the host's,
 * not the header's. */
#define CASCADE_COMMAND_LABEL_CHARS 32
#define CASCADE_MAX_COMMANDS_PER_PLUGIN 64u
#define CASCADE_MAX_PLATE_COMMANDS_PER_PLUGIN 16u
/* set_command_flags (hosts from 0.99.118). ROW_ONLY: the command exists so a panel row can be pressed (CASCADE_ROW_FLAG_KEY) - the host does
 * NOT also draw it as a key on your plate. Everything else is unchanged: it counts towards the total above (not towards the plate's), a row
 * bound to it is a key, and its press arrives through poll_command. */
#define CASCADE_COMMAND_FLAG_ROW_ONLY 0x00000001u

typedef struct CascadeHostApi {
    /* sizeof(CascadeHostApi) as the HOST compiled it. THIS IS THE TABLE'S
     * VERSION: see HOST API LEVEL 1 above, and use CASCADE_HOST_HAS(). */
    uint32_t structSize;

    /* Opaque host context. Pass it back unchanged as the first argument of
     * every call below; it is not a pointer the plugin may inspect. */
    void *ctx;

    /* Where the receiver is tuned, in Hz, and what it is sampling at. 0 when
     * no device is open. */
    double (*centre_hz)(void *ctx);
    double (*sample_rate_hz)(void *ctx);

    /* Asks the receiver to tune. See the safety rule above. */
    int32_t (*request_tune)(void *ctx, double centreHz);

    /* Milliseconds since the Unix epoch, UTC. Supplied by the host rather
     * than taken from the plugin's own clock so that everything in the
     * application agrees on the time - and so a future recorded-playback mode
     * can hand a plugin the timestamp of the SAMPLES rather than the wall
     * clock, which is exactly what a pass predictor replaying a capture
     * needs. */
    int64_t (*unix_time_ms)(void *ctx);

    /* ===== HOST API LEVEL 1 - everything below is appended; check with
     * CASCADE_HOST_HAS / CASCADE_HOST_COVERS before use. ================== */

    /* CASCADE_HOST_API_LEVEL of the host that filled this table. */
    uint32_t apiLevel;
    /* The host's CASCADE_CAP_ALL_KNOWN: capability bits it will use. The one exception is CASCADE_CAP_NOTICES (0.99.118): that bit is
     * set only by a window that actually shows a plugin's notices, so a plugin that wants its notice shown by the host tests it, and
     * otherwise keeps showing its own notice in its page (see "DOES THIS HOST SHOW NOTICES?" below). */
    uint32_t knownCapabilities;
    /* "FoxSDR" and its version ("0.99.31"). Static, NUL-terminated. For
     * diagnostics and messages - never branch on them; branch on
     * CASCADE_HOST_HAS and apiLevel. */
    const char *hostName;
    const char *hostVersion;

    /* ---- Receiver state: reads. Any thread, never wait. ------------------ */

    /* Fills `out` (set out->structSize first). CASCADE_API_OK; or
     * BAD_ARGUMENT for a NULL/short struct; BUSY in the rare case the read
     * kept overlapping a publish (see THREADING); DETACHED. */
    int32_t (*get_state)(void *ctx, CascadeReceiverState *out);

    /* Gain stage `index` (0 .. state.gainCount-1) of the open radio.
     * NOT_FOUND past the end (including "no radio open"). */
    int32_t (*get_gain)(void *ctx, uint32_t index, CascadeGainInfo *out);

    /* The sample rates the open radio offers, in Hz, as its driver lists
     * them - the values set_sample_rate is sure to accept. Copies up to `cap`
     * into `out` and returns HOW MANY THERE ARE, which may be more than `cap`
     * (pass cap 0 to ask the count). 0 with no radio open. BAD_ARGUMENT for
     * a NULL `out` with a non-zero `cap`. */
    int32_t (*get_sample_rates)(void *ctx, double *out, uint32_t cap);

    /* The receiver's stream clock. See CascadeStreamInfo. */
    int32_t (*get_stream_info)(void *ctx, CascadeStreamInfo *out);

    /* ---- Receiver control: REQUESTS, applied on the GUI thread's next
     * frame. OK = accepted and queued. Any thread. See PERMISSION above. -- */

    /* TUNE grant. Puts the tuned channel on `tunedHz` (0 < f < 1e12) the way
     * the frequency readout does: the VFO offset is kept and the radio's
     * centre moves. (request_tune, by contrast, moves the centre itself.) */
    int32_t (*set_frequency)(void *ctx, double tunedHz);
    /* TUNE grant. |offset| < 1e8; the host clamps it into the live band. */
    int32_t (*set_vfo_offset)(void *ctx, double offsetHz);

    /* SETTINGS grant. CASCADE_DEMOD_NFM .. _RAW. The bandwidth moves to that
     * mode's default, exactly as the mode keys do; follow with set_bandwidth
     * to choose another. UNCHANGED or an unknown mode is OUT_OF_RANGE. */
    int32_t (*set_mode)(void *ctx, uint32_t demodMode);
    /* SETTINGS grant. 100 Hz .. 10 MHz; clamped to the live channel. */
    int32_t (*set_bandwidth)(void *ctx, double hz);
    /* SETTINGS grant. Threshold in dB, -200 .. +20 (-200 = always open). */
    int32_t (*set_squelch)(void *ctx, double thresholdDb);
    /* SETTINGS grant. NO_DEVICE without a radio; the radio may round or
     * refuse, and get_state says what it did. */
    int32_t (*set_sample_rate)(void *ctx, double hz);
    /* SETTINGS grant. `name` exactly as get_gain reported it (copied). */
    int32_t (*set_gain)(void *ctx, const char *name, double db);
    /* SETTINGS grant. The radio's own AGC; UNSUPPORTED if it has none. */
    int32_t (*set_device_agc)(void *ctx, int32_t on);
    /* SETTINGS grant. Start (non-zero) or stop the receiver. */
    int32_t (*set_running)(void *ctx, int32_t running);
    /* SETTINGS grant. The user's volume dial, 0..1. */
    int32_t (*set_volume)(void *ctx, double volume);
    /* SETTINGS grant. The user's mute. */
    int32_t (*set_muted)(void *ctx, int32_t muted);

    /* ---- Spectrum and waterfall marks. Any thread, no grant. ------------- */

    /* Adds, or replaces by id, one mark. LIMIT past
     * CASCADE_MAX_MARKERS_PER_PLUGIN. The struct and its label are copied. */
    int32_t (*set_marker)(void *ctx, const CascadeMarker *marker);
    /* NOT_FOUND for an id this plugin has not set. */
    int32_t (*remove_marker)(void *ctx, uint32_t id);
    /* Removes all of this plugin's marks. The host also removes them when the
     * plugin is stopped or unloaded. */
    int32_t (*clear_markers)(void *ctx);

    /* ---- The plugin's own settings, persisted by the host in its config
     * file, keyed on the plugin's NAME (so they survive an upgrade, which
     * changes the file name). Any thread EXCEPT the real-time thread, which
     * gets CASCADE_API_WRONG_THREAD: these copy up to 4 KB and may allocate.
     * No grant. A plugin sees only its own keys. -------------------------- */

    /* Returns the value's length in bytes (>= 0) and copies as much of it as
     * fits, always NUL-terminated when cap > 0 - so a return >= cap means it
     * was cut. NOT_FOUND when the key is not set. */
    int32_t (*settings_get)(void *ctx, const char *key, char *buf, size_t cap);
    /* Stores `value` (copied); NULL deletes the key. LIMIT past
     * CASCADE_MAX_SETTINGS_PER_PLUGIN keys, OUT_OF_RANGE for a value too
     * long, BAD_ARGUMENT for a bad key or a value that is not UTF-8.
     *
     * Written to disk by the host's own config save, not by the call: within
     * a few seconds while the application runs. The application's LAST save
     * happens before plugins are destroyed at exit, so a value first set from
     * inside destroy() is not guaranteed to reach the disk - store a setting
     * when it CHANGES, not on the way out. */
    int32_t (*settings_set)(void *ctx, const char *key, const char *value);

    /* ---- Telling the user something. Any thread, no grant. -------------- */

    /* One message at CASCADE_LOG_*. Copied; cut at CASCADE_LOG_TEXT_BYTES.
     * BUSY when the host's queue is full (it holds 256 between frames). The
     * host does NOT write these into its diagnostic log or any report: they
     * are shown, not collected. */
    int32_t (*log)(void *ctx, uint32_t level, const char *text);

    /* ---- Commands: keys on the plugin's plate. Any thread, no grant. ---- */

    /* Adds, or relabels, command `id` (non-zero). LIMIT past
     * CASCADE_MAX_COMMANDS_PER_PLUGIN in all, or when CASCADE_MAX_PLATE_COMMANDS_PER_PLUGIN
     * are already keys on the plate (a new command is one until set_command_flags marks it). */
    int32_t (*add_command)(void *ctx, uint32_t id, const char *label);
    /* NOT_FOUND for an id this plugin has not added. */
    int32_t (*remove_command)(void *ctx, uint32_t id);
    /* Takes the oldest press of one of this plugin's commands: returns 1 and
     * sets *id, or 0 when none is waiting. Presses wait in a queue of 16 per
     * plugin; the oldest is dropped past that. Poll it from wherever the
     * plugin already runs regularly (a poll_rows, a process()). */
    int32_t (*poll_command)(void *ctx, uint32_t *id);

    /* ---- CASCADE_CAP_SETTINGS_UI (FoxSDR 0.99.43) - appended, Level 1. ---
     * Any thread, no grant, never waits. -------------------------------- */

    /* Advances whenever any of THIS plugin's settings values change through
     * the host's OWN drawn fields (CascadeSettingSpec) - once per accepted
     * edit, never on the way down. Starts above zero, so 0 means "never
     * read"; compare against the last value seen and re-read only the keys
     * that matter with settings_get. A plugin's OWN settings_set calls do
     * NOT advance this counter - it reports changes the HOST made on the
     * user's behalf, exactly the way tuneSeq etc. report changes the user
     * made through the host's own controls, not through request_tune. */
    uint64_t (*settings_seq)(void *ctx);

    /* ---- Schedule hints (appended after host API level 2: check CASCADE_HOST_HAS(host, set_schedule_hint)). Any thread, no grant. ------------ */

    /* Adds, or replaces by id, one hint. OK; BAD_ARGUMENT (NULL, a short struct, a non-finite number, losUnixMs not after aosUnixMs); OUT_OF_RANGE (kind,
     * frequency, elevation, a span over 24 h, a mode over 8); LIMIT past CASCADE_MAX_SCHEDULE_HINTS_PER_PLUGIN. The struct and its text are copied. */
    int32_t (*set_schedule_hint)(void *ctx, const CascadeScheduleHint *hint);
    /* Removes all of this plugin's hints. The host also removes them when the plugin is stopped or unloaded. */
    int32_t (*clear_schedule_hints)(void *ctx);

    /* ---- Decode events (appended after host API level 2: check CASCADE_HOST_HAS(host, post_event)). Any thread, no grant. ---------------------- */

    /* Posts one event as this plugin. The struct and its text are copied. OK; BAD_ARGUMENT (NULL, a short struct, a kind that is empty or not [a-z0-9._-]
     * of at most 23 bytes, a non-finite frequency); OUT_OF_RANGE (a frequency below 0 or above 6 GHz); DETACHED when the plugin is not live. The host
     * assigns plugin, seq, unixMs and flags. Posting is bounded: the ring holds CASCADE_EVENT_RING events and drops the oldest, so a plugin that posts
     * without limit only costs readers the events it displaced. */
    int32_t (*post_event)(void *ctx, const CascadeEvent *event);
    /* Copies, oldest first, up to `cap` events with seq above `afterSeq` into `out` (each `out[i].structSize` must be set to sizeof(CascadeEvent); a
     * shorter struct is filled as far as it goes). Returns how many were written (>= 0) or an error. Events of another plugin that set
     * CASCADE_FLAG_PRIVATE_DATA are skipped. A reader that fell more than CASCADE_EVENT_RING behind finds the oldest still held: compare seq to see the gap. */
    int32_t (*read_events)(void *ctx, uint64_t afterSeq, CascadeEvent *out, uint32_t cap);
    /* The newest sequence number the host has assigned (0 = none yet): cheap to poll, so a plugin calls read_events only when it moved. */
    uint64_t (*events_seq)(void *ctx);

    /* ---- Recorder (appended after host API level 2; wiring lane C: check CASCADE_HOST_HAS(host, recorder_start)). SETTINGS grant. ---------------- */

    /* Asks for an audio take under `label` (1 to 32 bytes of [A-Za-z0-9._-]). CASCADE_API_OK: accepted and queued; CASCADE_API_DENIED (no SETTINGS grant, or the
     * plugin is stopped); CASCADE_API_BAD_ARGUMENT (NULL, empty or an unusable label); CASCADE_API_OUT_OF_RANGE (a label over 32 bytes); CASCADE_API_BUSY (the
     * plugin's small request queue is full: ask again next block); CASCADE_API_DETACHED. Whether the take really began is not answered here: the host
     * refuses it while the radio is already recording or a file is being finished, and says so in its own log. */
    int32_t (*recorder_start)(void *ctx, const char *label);
    /* Ends the take THIS plugin started (no effect on any other). Same codes; a stop with no take of this plugin's running is accepted and does nothing. */
    int32_t (*recorder_stop)(void *ctx);

    /* ---- Symbol rate, open-a-page and open-the-library-folder (appended after host API level 2; wiring lane C): check CASCADE_HOST_HAS(host, symbol_rate) etc. ---- */

    /* The symbol rate in baud that the USER has set for the receiver (a number field on the host's own screen), 0 when none is set. Cheap to poll; a decoder that can
     * use it (a PSK or FSK decoder with a choice of rates) reads it at the start of a block. It is a hint from the user, never a measurement. */
    double (*symbol_rate)(void *ctx);
    /* Asks the host to offer the user a button that opens `url` in their web browser: for a library the plugin needs and the user must fetch. NOTHING OPENS HERE.
     * The host shows the address and the plugin's name, and opens it only when the user presses that button. The address must be https:// (nothing else is
     * accepted), at most CASCADE_OPEN_URL_CHARS-1 bytes of printable ASCII with no space, no user name or password, a host name, no backslash. One request per
     * plugin is held: a new one replaces the old. CASCADE_API_OK: held; CASCADE_API_BAD_ARGUMENT (NULL, empty, not an acceptable address); CASCADE_API_OUT_OF_RANGE
     * (too long); CASCADE_API_DENIED (the plugin is stopped); CASCADE_API_DETACHED. */
    int32_t (*request_open_url)(void *ctx, const char *url);
    /* Asks the host to offer a button that opens THIS PLUGIN'S OWN LIBRARY FOLDER in the file manager (the host makes the folder; the plugin cannot name any
     * other path). Same rules and codes as request_open_url, without an argument. */
    int32_t (*request_open_library_folder)(void *ctx);

    /* ---- Which radio, and a fault report (appended after host API level 2; engine fixes 7): check CASCADE_HOST_HAS(host, radio_index) etc. Any thread, no grant. ---- */

    /* The number of the radio this plugin runs on, as the host numbers its radios: 1 to 8 (1 is the first radio). Cheap: a plugin that labels its output with the radio
     * reads it where it labels. It can change while the plugin runs (the user moves the plugin to another radio; its instances are rebuilt then), so read it again
     * where you label rather than keeping it for the life of the process. CASCADE_API_DETACHED (a negative number) when the plugin is not live; never 0. An older host
     * has no such member: CASCADE_HOST_HAS is false there and the plugin labels nothing. */
    int32_t (*radio_index)(void *ctx);
    /* Tells the host that a program this plugin runs beside itself crashed, stalled, broke or was given up on (`kind` is one of CASCADE_FAULT_*; `count` how many times
     * since the last report, 1 to CASCADE_FAULT_COUNT_MAX). The host files it as an anonymous report, at most one per plugin and kind in a minute and one a session on the
     * feed; no identifier, path or text crosses the call and the host adds none. CASCADE_API_OK: accepted (the host may hold the report back: OK is not an answer to
     * "was it sent"); CASCADE_API_BAD_ARGUMENT (a kind that is not one of the four, a count of 0); CASCADE_API_OUT_OF_RANGE (a count over the maximum); CASCADE_API_BUSY (this
     * plugin already reported this kind in the last minute: keep counting and report the sum later); CASCADE_API_DETACHED. An older host has no such member:
     * CASCADE_HOST_HAS is false and the plugin keeps its own log. */
    int32_t (*report_fault)(void *ctx, uint32_t kind, uint32_t count);

    /* ---- Column headings that change (appended FoxSDR 0.99.118): check CASCADE_HOST_HAS(host, panel_columns_changed). Any thread, no grant, never waits. ---- */

    /* "The column headings of my panel (and of my instrument's memory rows) have changed: ask again." The host calls columns() again on the thread
     * that polls your rows - before its next poll_rows, or, when you call this from INSIDE poll_rows, straight after that call, so the headings and
     * the rows it just took go together. The number of columns may change too (1 to CASCADE_PANEL_MAX_COLUMNS). Without this call the host keeps
     * what columns() answered after create(), as it always did. Call it when something changed, not on every poll. CASCADE_API_OK, or
     * CASCADE_API_DETACHED when the plugin is not live. An older host has no such member: CASCADE_HOST_HAS is false there and the headings stay as
     * they were first read, so a plugin whose headings can change needs another way to show them on such a host. */
    int32_t (*panel_columns_changed)(void *ctx);

    /* ---- A command's flags (appended FoxSDR 0.99.118): check CASCADE_HOST_HAS(host, set_command_flags). Any thread, no grant. ------------ */

    /* Replaces the flags (CASCADE_COMMAND_FLAG_*) of command `id`, which add_command has added. A command starts with none: it is a key on your
     * plate. add_command again (a relabel) keeps them; remove_command forgets them with the command. CASCADE_API_OK; CASCADE_API_NOT_FOUND for
     * an id this plugin has not added; CASCADE_API_UNSUPPORTED, and nothing changed, for a bit this host does not know; CASCADE_API_DETACHED; CASCADE_API_LIMIT, and nothing
     * changed, when taking ROW_ONLY away would put one more key on a full plate (0.99.122).
     * An older host has no such member (CASCADE_HOST_HAS false): every command is a key on the plate there, as it always was - the rows that
     * name the command work the same. */
    int32_t (*set_command_flags)(void *ctx, uint32_t id, uint32_t flags);
} CascadeHostApi;

/*
 * ==========================================================================
 * CASCADE_CAP_SETTINGS_UI - fields the HOST draws, for the user to fill in.
 * ==========================================================================
 *
 * Everything else a plugin can show the user is something the PLUGIN
 * computed: decoded text, a track, a panel row. A settings field is the one
 * case the plugin cannot fill in for itself - a callsign, a station name, a
 * threshold - and until this bit existed there was no way to ask for it at
 * all. The settings STORE (settings_get/settings_set, CASCADE_CAP_HOST_CLIENT)
 * already existed; what was missing was a way for the user to put anything
 * into it apart from a plugin's own hard-coded defaults.
 *
 * THE PLUGIN DESCRIBES THE FORM; THE HOST DRAWS IT AND OWNS THE VALUES. A
 * plugin declares a small, static, per-plugin-lifetime table of
 * CascadeSettingSpec entries - key, label, kind, limits. The host renders one
 * editable field per entry, wherever that plugin's controls already appear
 * (its own window, and the patch page's node for it), and writes accepted
 * edits straight into the SAME settings store settings_get already reads -
 * there is no second copy and no round trip through the plugin to accept an
 * edit. The plugin finds out a value changed by comparing settings_seq
 * (CascadeHostApi, above) against the last value it saw, then re-reads with
 * settings_get exactly as it would read a setting it stored itself.
 *
 * THIS IS A FORM, NOT A COMMAND CHANNEL. There is no callback and no create/
 * destroy pair here, on purpose: like CASCADE_CAP_PRESET, the table describes
 * a property of the PLUGIN, not of a running instance, and is valid to read
 * before anything is created. A BOOL kind is exactly a settings value of "1"
 * or "" (unset/"0"), so a "Report to X" toggle costs nothing beyond one more
 * entry in the same table - there is no separate boolean store.
 *
 * A PATH KIND (0.99.74) IS A TEXT FIELD FOR A FILE'S LOCATION: the host draws a
 * BROWSE FILES key beside the box that opens its file dialog (offering programs
 * first when the placeholder ends in ".exe"), and what is stored is the path as
 * UTF-8 text, at most maxLength bytes, which the host never opens or checks.
 *
 * VALIDATION IS THE PLUGIN'S JOB. The host enforces only `maxLength` (TEXT,
 * PATH) and that NUMBER/BOOL kinds parse as such; a callsign's shape, a locator's
 * four-or-six-character grid pattern, an antenna description's freeform text
 * - all of that is the plugin's to reject when it reads the value back, the
 * same way it would reject a malformed value from its own settings_set.
 *
 * WHY A NEW BIT AND NOT A GROWN CascadePanelApi. A panel is read-only rows the
 * plugin already knows how to fill; a settings field is the one thing on
 * screen the plugin does NOT get to fill, because filling it is the whole
 * point. Folding an editable field into CascadePanelRow would mean every host
 * that ever draws a panel has to know which cells are also inputs - a second,
 * incompatible meaning for a struct that has shipped for several ABI-3 point
 * releases. A new bit costs nothing to a plugin that does not declare it, and
 * an older host simply never draws the form, exactly like every bit above 0x04.
 */

#define CASCADE_SETTING_LABEL_CHARS 32
#define CASCADE_SETTING_PLACEHOLDER_CHARS 64
#define CASCADE_SETTING_DEFAULT_CHARS 64
#define CASCADE_MAX_SETTING_SPECS 32u /* per plugin; half of the store's 64 keys (raised from 16 in 0.99.109: a host older than that REFUSES TO LOAD a plugin whose table has 17..32 rows - validatePluginDesc returns SettingsUiBadTable and the whole plugin is rejected, not only its form; a plugin that must load on every host keeps to 16) */

/* Field kinds. An unknown kind is skipped (not drawn, not refused) so a
 * plugin built for a later host still shows the fields this host knows. */
#define CASCADE_SETTING_TEXT 0u   /* a text box, up to maxLength UTF-8 bytes */
#define CASCADE_SETTING_NUMBER 1u /* a numeric field; stored as decimal text */
#define CASCADE_SETTING_BOOL 2u   /* a checkbox/toggle; stored as "1" or "" */
#define CASCADE_SETTING_PATH 3u   /* a file path: a text box plus a BROWSE key that opens the host's file dialog (hosts from 0.99.74; older hosts skip the field) */
#define CASCADE_SETTING_PASSWORD 4u /* a secret typed as text - a password, a key, a token: stored exactly as a TEXT field is (up to maxLength clean UTF-8 bytes), but drawn as a MASKED box, and never shown, echoed or logged by the host (hosts from 0.99.105, the first with the Slint window; older hosts skip the field - so a plugin that needs the field on older hosts declares TEXT) */

typedef struct CascadeSettingSpec {
    /* sizeof(CascadeSettingSpec) as the PLUGIN compiled it. Checked; an
     * entry whose size the host does not recognise is skipped, not refused,
     * so a struct that grows later costs nothing to a plugin using the
     * fields that already existed. */
    uint32_t structSize;

    /* The settings_get/settings_set key this field reads and writes.
     * 1..63 bytes of [A-Za-z0-9._-], NUL-terminated - the same alphabet the
     * store already requires. */
    char key[CASCADE_SETTING_KEY_CHARS];

    /* Shown beside the field, e.g. "Callsign", "Locator", "Report to PSK
     * Reporter". NUL-terminated UTF-8, no newlines. */
    char label[CASCADE_SETTING_LABEL_CHARS];

    /* CASCADE_SETTING_*. */
    uint32_t kind;

    /* TEXT and PATH: the field's limit in UTF-8 bytes, 1..CASCADE_SETTING_VALUE_
     * BYTES-1. Ignored for NUMBER and BOOL (0 is fine there). */
    uint32_t maxLength;

    /* Shown in the field while it is empty; never stored. May be "".
     * NUL-terminated UTF-8. Ignored for BOOL. */
    char placeholder[CASCADE_SETTING_PLACEHOLDER_CHARS];

    /* What settings_get returns before the user has ever set this key (i.e.
     * CASCADE_API_NOT_FOUND from the store): the host shows this value in the
     * field from the start, and a plugin reading NOT_FOUND from settings_get
     * should treat it exactly as if this were the value already stored, so
     * both paths agree. "" for TEXT means "field starts empty"; "0" or "" for
     * BOOL means "starts unchecked"; a BOOL default of "1" means "starts
     * checked" (e.g. this is NOT how "Report to PSK Reporter" should default -
     * that field's default MUST be "" so nothing is ever sent until the user
     * both fills in a callsign and switches it on). NUL-terminated UTF-8. */
    char defaultValue[CASCADE_SETTING_DEFAULT_CHARS];
} CascadeSettingSpec;

typedef struct CascadeSettingsUiApi {
    /* sizeof(CascadeSettingsUiApi) as the PLUGIN compiled it. Checked. */
    uint32_t structSize;

    /* Number of entries at `specs`, 1..CASCADE_MAX_SETTING_SPECS. */
    uint32_t count;

    /* `count` entries, static storage, non-NULL, valid for as long as the
     * module is loaded - the same lifetime rule as every other static table
     * in this header. Order is display order. */
    const CascadeSettingSpec *specs;
} CascadeSettingsUiApi;

/*
 * NAMED CHOICES (CASCADE_CAP_SETTING_CHOICES, 0.99.109, wiring lane C) - a field whose values have NAMES.
 *
 * A combined plugin (hf-keyboard-modes) has a "mode" setting whose values are 1, 2, 3...; until now the form could only show a number box ("Mode 1PSK 2Olivia
 * 3MFSK16 4DEX"). A plugin that declares this capability names the values, and a host that knows it draws a DROP-DOWN of the names instead.
 *
 * HOW A PLUGIN DECLARES ONE. The field is declared in the ordinary settings table as a NUMBER (or a TEXT) whose default is one of the option values, exactly as
 * before; THAT is what a host older than this one draws, so the plugin stays usable there (a number box, with the plugin's own placeholder as the hint:
 * "1=PSK 2=Olivia"). Then, in a SECOND table under this capability, each such key is given its options. A host that knows the capability replaces the box of that
 * key with a drop-down; what is stored is still the option's `value` text, so settings_get returns the same text on every host.
 *
 *   * `key` must name a TEXT or NUMBER field of the settings table (not BOOL, PATH or PASSWORD); a choice for any other key is ignored.
 *   * An option whose `value` is not valid for the field (a NUMBER's must be a decimal number; a TEXT's must fit its maxLength and be a clean line), a repeated
 *     value, and an empty `value` are skipped; with fewer than two options left the field stays a plain box. `label` is shown as-is (never translated); an
 *     empty label shows the value.
 *   * The host refuses to store anything that is not one of the options (SettingEditResult::NotAnOption); a value already in the store that matches none
 *     (written by the plugin itself, or by an older host) is shown as it is, unselected, until the user picks one.
 *   * An older host never sees the table: it ignores the capability bit (ABI 3: unknown bits are ignored), so the plugin LOADS there and shows the number box.
 *   * structSize of each struct is checked; the table is refused (the plugin is rejected, like any other malformed table) when count is 0 or above
 *     CASCADE_MAX_SETTING_CHOICE_LISTS or choices is NULL; an ENTRY of an unrecognised size is skipped.
 */
#define CASCADE_MAX_SETTING_CHOICE_LISTS 16u
#define CASCADE_CHOICE_MAX_OPTIONS 32u
#define CASCADE_CHOICE_VALUE_CHARS 16
#define CASCADE_CHOICE_LABEL_CHARS 32

typedef struct CascadeChoiceOption {
    /* The text stored in the settings store when this option is picked: 1..15 bytes, NUL-terminated. */
    char value[CASCADE_CHOICE_VALUE_CHARS];
    /* What the drop-down shows, NUL-terminated UTF-8, no newlines. */
    char label[CASCADE_CHOICE_LABEL_CHARS];
} CascadeChoiceOption;

typedef struct CascadeSettingChoice {
    /* sizeof(CascadeSettingChoice) as the PLUGIN compiled it. An entry of another size is skipped. */
    uint32_t structSize;
    /* The key of a TEXT or NUMBER field in the settings table. */
    char key[CASCADE_SETTING_KEY_CHARS];
    /* Number of valid entries in `options`, 2..CASCADE_CHOICE_MAX_OPTIONS. */
    uint32_t optionCount;
    CascadeChoiceOption options[CASCADE_CHOICE_MAX_OPTIONS];
} CascadeSettingChoice;

typedef struct CascadeSettingChoicesApi {
    /* sizeof(CascadeSettingChoicesApi) as the PLUGIN compiled it. Checked. */
    uint32_t structSize;
    /* Number of entries at `choices`, 1..CASCADE_MAX_SETTING_CHOICE_LISTS. */
    uint32_t count;
    /* `count` entries, static storage, non-NULL, valid for as long as the module is loaded. */
    const CascadeSettingChoice *choices;
} CascadeSettingChoicesApi;

/*
 * ==========================================================================
 * NOTICES (CASCADE_CAP_NOTICES, 0.99.118) - something the user must read, and may accept, before a feature is switched on.
 * ==========================================================================
 *
 * Until this bit a plugin that needed such an answer (a pager decoder before it shows positions) had to draw the notice inside its own page, where a user who
 * had just updated it did not know to look. A plugin now DECLARES its notices; the host shows each one that is waiting for an answer as soon as the plugin has
 * been installed or updated from the plugin store, and lists all of them afterwards under "Notices" on the plugin's page, where each can be accepted later or
 * withdrawn.
 *
 * THE PLUGIN KEEPS ITS OWN CONSENT. The host stores nothing about a notice: it asks get_state() what the plugin's record says and it passes the user's answer to
 * answer(), which records it as the plugin sees fit (for example, in its own settings: a fingerprint of the words, the date and the host's version). A plugin whose
 * words change reports UNANSWERED again and is asked again. NOTHING IS ACCEPTED FOR THE USER: the host never calls answer() with ACCEPT except when the user has
 * ticked that notice's own box, and "Not now" calls nothing.
 *
 * NOTHING HERE LEAVES THE PC. The host shows notices in its own windows on this computer only; a remote session (the web page, a control program) can neither see
 * nor answer one, and no report, log line or web page carries a notice's id, words, state or date.
 *
 * MODULE-LEVEL FUNCTIONS, NO INSTANCE. Like the preset and settings tables, this describes the PLUGIN, not a running copy of it: get_state() and answer() may be
 * called when nothing has been created and attach() has never run - the plugin may be asleep or stopped. So they must work from the module's own static state and
 * the CascadeNoticeHost they are handed, and MUST NOT start a thread, open a device or a socket, or do any radio or network work: the user has not answered yet.
 * They are called on the thread that creates and polls the plugin's panel, never on the thread that decodes; a plugin whose decoding thread reads the consent must
 * make that read safe itself. Return promptly.
 *
 * A RUNNING PLUGIN HEARS OF AN ANSWER the way it hears of an edited setting: a settings value the host writes on its behalf through the CascadeNoticeHost advances
 * CascadeHostApi::settings_seq.
 *
 * DOES THIS HOST SHOW NOTICES? In attach(), test (host->knownCapabilities & CASCADE_CAP_NOTICES) after CASCADE_HOST_COVERS(host, knownCapabilities). The bit is set
 * only by a host that shows them: an older FoxSDR, a headless engine and the Legacy window leave it clear, and there the plugin must go on showing its notice inside
 * its own page, as before. (An older host ignores this capability altogether, so declaring it costs nothing there.)
 */
#define CASCADE_MAX_NOTICES 8u             /* per plugin */
#define CASCADE_NOTICE_ID_CHARS 32         /* an id is 1..31 bytes of [A-Za-z0-9._-] */
#define CASCADE_NOTICE_TITLE_BYTES 128u    /* a title, with its terminator */
#define CASCADE_NOTICE_TICK_BYTES 256u     /* the tick's sentence, with its terminator */
#define CASCADE_NOTICE_BODY_BYTES 8192u    /* the notice's words, with the terminator */
#define CASCADE_NOTICE_DATE_CHARS 16       /* "YYYY-MM-DD" and its terminator */

/* CascadeNoticeState::state. */
#define CASCADE_NOTICE_UNANSWERED 0u /* waiting: the host shows it at install and update time */
#define CASCADE_NOTICE_ACCEPTED 1u
#define CASCADE_NOTICE_DECLINED 2u   /* answered no, or withdrawn - the plugin's own choice of words for it; not shown again at update */

/* CascadeNoticesApi::answer. */
#define CASCADE_NOTICE_ANSWER_ACCEPT 1u   /* the user ticked this notice's box */
#define CASCADE_NOTICE_ANSWER_WITHDRAW 2u /* the user took the acceptance back */

/*
 * What get_state() and answer() may ask of the host: this plugin's own settings, the time and the host's version - nothing that can move the receiver, make a
 * sound or reach the network. It is NOT CascadeHostApi and it is valid only for the length of the call: do not keep the pointer. The functions have the contract
 * of the CascadeHostApi members of the same name (settings_set with NULL deletes the key).
 */
typedef struct CascadeNoticeHost {
    uint32_t structSize; /* sizeof(CascadeNoticeHost) as the HOST compiled it */
    void *ctx;           /* pass it back unchanged */
    int32_t (*settings_get)(void *ctx, const char *key, char *buf, size_t cap);
    int32_t (*settings_set)(void *ctx, const char *key, const char *value);
    int64_t (*unix_time_ms)(void *ctx);
    const char *hostVersion; /* "0.99.118" */
} CascadeNoticeHost;

/* One notice. The strings are static, UTF-8 and valid for as long as the module is loaded; they are shown as they are, never translated. */
typedef struct CascadeNoticeSpec {
    /* sizeof(CascadeNoticeSpec) as the PLUGIN compiled it. An entry of another size is skipped. */
    uint32_t structSize;
    /* Stable across versions: the host passes it to get_state() and answer(). 1..31 bytes of [A-Za-z0-9._-], unique within the plugin. */
    char id[CASCADE_NOTICE_ID_CHARS];
    const char *title;     /* one line, under CASCADE_NOTICE_TITLE_BYTES */
    const char *body;      /* plain text; '\n' separates paragraphs; under CASCADE_NOTICE_BODY_BYTES */
    const char *tickLabel; /* the words beside the tick box, e.g. "I understand and accept this."; one line, under CASCADE_NOTICE_TICK_BYTES */
} CascadeNoticeSpec;

typedef struct CascadeNoticeState {
    uint32_t structSize; /* set by the HOST to sizeof(CascadeNoticeState) as it compiled it */
    uint32_t state;      /* CASCADE_NOTICE_UNANSWERED / _ACCEPTED / _DECLINED */
    /* The day of the answer, "YYYY-MM-DD", NUL-terminated; "" when unanswered or not kept. */
    char date[CASCADE_NOTICE_DATE_CHARS];
} CascadeNoticeState;

typedef struct CascadeNoticesApi {
    /* sizeof(CascadeNoticesApi) as the PLUGIN compiled it. Checked. */
    uint32_t structSize;
    /* Number of entries at `notices`, 1..CASCADE_MAX_NOTICES. */
    uint32_t count;
    /* `count` entries, static storage, non-NULL. */
    const CascadeNoticeSpec *notices;
    /* What the plugin's own record says about notice `id`. CASCADE_API_OK with *out filled; any other code means "cannot tell now" (a refused settings read, for
     * one), and the host then neither asks about the notice nor offers a tick for it until a later call answers. NEVER report an acceptance you cannot read. */
    int32_t (*get_state)(const CascadeNoticeHost *host, const char *id, CascadeNoticeState *out);
    /* The user's answer, CASCADE_NOTICE_ANSWER_*. Record it and answer CASCADE_API_OK, or a negative CASCADE_API_* code when it could not be recorded - the host
     * then shows the notice as it was. An answer that cannot be kept must not be taken. */
    int32_t (*answer)(const CascadeNoticeHost *host, const char *id, uint32_t answer);
} CascadeNoticesApi;

/*
 * ==========================================================================
 * CASCADE_CAP_PRESET - "where do I listen for this?"
 * ==========================================================================
 *
 * A decoder knows the frequency it is for and the user usually does not.
 * Installing an ADS-B decoder and then having to find out for yourself that
 * ADS-B lives at 1090 MHz, and that it wants 2 MS/s of raw bandwidth rather
 * than a narrow channel, is the difference between a plugin that works when
 * you click it and one that appears to do nothing.
 *
 * So a plugin may declare the places it expects to be used. The host offers
 * them as one click each: tune there, put the receiver into the right mode,
 * and open whatever windows that plugin contributes.
 *
 * THIS IS A SUGGESTION, NOT A TUNE. Nothing here lets a plugin move the
 * receiver - only the USER clicking one of these does, and CASCADE_CAP_
 * HOST_CLIENT with its separate per-plugin permission remains the only way a
 * plugin can retune anything on its own. A plugin declaring a preset is
 * publishing a fact about the mode it decodes, in the same spirit as its name
 * and its licence.
 *
 * WHY A NEW CAPABILITY BIT AND NOT AN ABI BUMP. This is exactly the case
 * version 3 restructured the descriptor for: a new bit plus a new table type,
 * costing nothing to plugins that do not declare it and refusing nothing on a
 * host that does not know it. Plugins built before this bit existed keep
 * loading unchanged.
 */

#define CASCADE_PRESET_LABEL_CHARS 48

/* Demodulator, matching what the host offers. A preset naming a mode the host
 * does not implement is ignored rather than refused - the tune still
 * happens, which is the part that matters. */
#define CASCADE_DEMOD_UNCHANGED 0u /* leave the receiver's mode alone */
#define CASCADE_DEMOD_NFM 1u
#define CASCADE_DEMOD_WFM 2u
#define CASCADE_DEMOD_AM 3u
#define CASCADE_DEMOD_DSB 4u
#define CASCADE_DEMOD_USB 5u
#define CASCADE_DEMOD_CW 6u
#define CASCADE_DEMOD_LSB 7u
#define CASCADE_DEMOD_RAW 8u

/*
 * Tune the DEVICE's centre frequency to `frequencyHz` rather than putting the
 * VFO there.
 *
 * The distinction is not cosmetic and gets one of the two kinds of decoder
 * wrong if ignored. An audio decoder wants its signal in the tuned channel, so
 * the VFO goes to the frequency. An I/Q decoder is handed the whole raw device
 * band and does its own tuning inside it, so what it needs is the BAND to
 * contain its signal - and ADS-B at 1090 MHz with a VFO offset of a few
 * hundred kHz would otherwise sit the device slightly off, which is legal but
 * pointless.
 */
#define CASCADE_PRESET_DEVICE_CENTRE 0x00000001u

/* On automatic start/window opening, apply the first declared preset's
 * reception settings at the current tuned frequency (device centre + VFO),
 * even when already on a listed channel. Explicit preset presses still tune
 * frequencyHz. Opt-in; older hosts ignore this bit. */
#define CASCADE_PRESET_KEEP_TUNED_ON_START 0x00000002u

/* Use flat demodulated audio: set receiver de-emphasis to Off. Applies to
 * automatic setup and explicit preset presses. Older hosts ignore this bit. */
#define CASCADE_PRESET_FLAT_AUDIO 0x00000004u

/* Open the shared Decoder output window when applying this preset, including
 * when the plugin also declares a settings panel or another window. Requires
 * CASCADE_CAP_DECODER; plugins without text output ignore this request. */
#define CASCADE_PRESET_SHOW_TEXT_OUTPUT 0x00000008u

typedef struct CascadePreset {
    /* sizeof(CascadePreset) as the HOST compiled it; the host fills this in
     * before the call so the plugin can tell what it is filling. */
    uint32_t structSize;

    /* Shown on the button, e.g. "ADS-B 1090 MHz" or "APRS (Europe)". A plugin
     * with one preset may repeat its own name; a plugin with several must
     * distinguish them, because the label is all the user sees. NUL-terminated
     * UTF-8, no newlines. */
    char label[CASCADE_PRESET_LABEL_CHARS];

    /* Where to listen, in Hz. Must be > 0. */
    double frequencyHz;

    /* CASCADE_DEMOD_*. */
    uint32_t demodMode;

    /* Channel bandwidth in Hz, or 0 to leave the receiver's alone. */
    double bandwidthHz;

    /* Device sample rate the decoder needs, in Hz, or 0 for "no preference".
     * ADS-B needs at least 2 MS/s and simply cannot work below it, which is
     * the sort of thing a user should not have to discover from a decoder that
     * silently produces nothing. Advisory: the host applies it only if the
     * open device supports it. */
    double sampleRateHz;

    /* OR of CASCADE_PRESET_* flags. */
    uint32_t flags;
} CascadePreset;

typedef struct CascadePresetApi {
    /* sizeof(CascadePresetApi) as the PLUGIN compiled it. Checked. */
    uint32_t structSize;

    /* How many presets this plugin offers. Bounded by the host at a small
     * number; a plugin claiming hundreds is not one whose list belongs in a
     * menu. Must not throw. */
    uint32_t (*count)(void);

    /* Fills `out` for 0 <= index < count(). Returns 1 on success and 0 if the
     * index is out of range or the plugin declines to describe it. Called on
     * the GUI thread, never in real time, and not tied to any instance - a
     * preset is a property of the PLUGIN, not of a running decoder, so this
     * takes no handle and may be called before anything is created. */
    int32_t (*get)(uint32_t index, CascadePreset *out);
} CascadePresetApi;

/*
 * ==========================================================================
 * CASCADE_CAP_BASEMAP - map imagery, supplied by a plugin
 * ==========================================================================
 *
 * The host ships a coastline drawn from public-domain vector data, and that is
 * a deliberate floor rather than an ambition: it is small, offline, and free of
 * conditions a sold product would have to answer for. Real street-level map
 * imagery is a different matter - OpenStreetMap-derived tiles carry ODbL, and
 * the public tile servers exclude commercial use - so it cannot ship IN the
 * application.
 *
 * It can, however, arrive as a plugin the user installs and points at a tile
 * server they run themselves. That keeps the licence question where it
 * belongs: with the person who chose to serve the tiles. Install the plugin and
 * the map gets imagery; remove it and the map is exactly what it was.
 *
 * TILE SCHEME. The standard slippy-map XYZ arrangement: Web Mercator, zoom z,
 * with x increasing east from the antimeridian and y increasing SOUTH from the
 * north edge, 2^z tiles each way. This is what every raster tile server speaks,
 * so a plugin is a fetch and a decode rather than a coordinate exercise.
 *
 * THE HOST DRAWS IN MERCATOR WHILE A BASEMAP IS ACTIVE and reverts to
 * equirectangular without one. Tiles are Mercator by construction and
 * reprojecting them per frame would cost sharpness and time to preserve a
 * projection whose advantage - not misplacing polar orbits - matters precisely
 * when a satellite is being tracked, which is when street imagery is least
 * useful anyway.
 *
 * get_tile MUST NOT BLOCK. It is called for every visible tile of every
 * rendered frame, on the GUI thread. A plugin that fetches over a network must
 * start the request, return CASCADE_TILE_PENDING immediately, and answer
 * CASCADE_TILE_READY on some later call - a plugin that waits for the network
 * here freezes the whole application, radio included.
 */

/* A tile's pixels are OWNED BY THE PLUGIN and borrowed by the host between
 * get_tile and release_tile, exactly as an image decoder's are. */
typedef struct CascadeTile {
    /* sizeof(CascadeTile) as the HOST compiled it; filled before the call. */
    uint32_t structSize;

    uint32_t width;  /* normally 256; must equal the declared tileSize */
    uint32_t height;
    uint32_t format; /* CASCADE_IMAGE_RGB24 - the only format for now */
    uint32_t stride; /* bytes per row; >= width * 3 */

    const uint8_t *pixels; /* valid until release_tile, never NULL */
} CascadeTile;

#define CASCADE_TILE_READY 1
#define CASCADE_TILE_PENDING 0  /* being fetched; ask again on a later frame */
#define CASCADE_TILE_MISSING (-1) /* will never exist - do not ask again */

typedef struct CascadeBasemapApi {
    /* sizeof(CascadeBasemapApi) as the PLUGIN compiled it. Checked. */
    uint32_t structSize;

    /*
     * Attribution the host displays whenever this basemap is on screen.
     * Non-NULL and non-empty, and the host REFUSES the capability without it.
     *
     * That is not politeness. OpenStreetMap-derived data is ODbL and requires
     * attribution; a basemap plugin that could omit it would quietly put the
     * user in breach, and the whole reason imagery lives in a plugin is to keep
     * that obligation visible and attached to whoever supplies the tiles.
     */
    const char *attribution;

    uint32_t minZoom;
    uint32_t maxZoom;
    uint32_t tileSize; /* edge length in pixels; 64..CASCADE_TILE_SIZE_MAX */

    /* One instance. NULL on failure. */
    void *(*create)(void);

    /*
     * Offers the tile at (z, x, y). Returns CASCADE_TILE_READY with `out`
     * filled, CASCADE_TILE_PENDING if it is not available yet, or
     * CASCADE_TILE_MISSING if it never will be. MUST NOT BLOCK - see above.
     *
     * On READY the host owns a borrow of out->pixels until release_tile.
     */
    int32_t (*get_tile)(void *handle, uint32_t z, uint32_t x, uint32_t y,
                        CascadeTile *out);

    /* Returns a borrow taken by get_tile. Called once per READY. */
    void (*release_tile)(void *handle, const CascadeTile *tile);

    /* Status text: same contract as CascadeDecoderApi::poll_text. Where a
     * plugin says it cannot reach its server, which is the failure a user will
     * actually hit. */
    int32_t (*poll_text)(void *handle, char *buf, size_t cap);

    void (*destroy)(void *handle);
} CascadeBasemapApi;

#define CASCADE_TILE_SIZE_MAX 1024u

/* ---------------------------------------------------------------------------
 * CASCADE_CAP_TRACK_INFO - who a track actually is, looked up by a plugin.
 *
 * A track source gives the host an id (for aircraft, the 24-bit ICAO address
 * as six hex digits) and sometimes a label. Everything else about the target -
 * registration, airframe type, operator, country of registry - exists only in
 * registry databases. This capability lets a plugin supply that enrichment,
 * from whatever source IT chose: a web API, a local database file, anything.
 *
 * WHY A PLUGIN AND NOT THE APPLICATION. The lookup source determines both the
 * data licence and the privacy cost (an online lookup tells a third party
 * which aircraft this receiver hears, which is a coarse statement of where its
 * user lives). Keeping it in a plugin keeps those decisions with the person
 * who chose to install it - the same reasoning as CASCADE_CAP_BASEMAP, and the
 * catalogue's legalNotice mechanism is how the choice is made informed.
 *
 * get_info MUST NOT BLOCK. It is called on the GUI thread, per frame, for
 * targets on screen. A plugin that consults anything slow must queue the id,
 * return CASCADE_INFO_PENDING, and answer READY on a later call. The host
 * caches every READY and MISSING answer, so each id is asked about until it is
 * answered ONCE, not for ever.
 *
 * Strings in CascadeTrackInfo are OWNED BY THE PLUGIN and borrowed by the
 * host between get_info and release_info, exactly as tile pixels are. A field
 * with nothing to say is NULL or empty; the host shows what it gets.
 */

typedef struct CascadeTrackInfo {
    /* sizeof(CascadeTrackInfo) as the HOST compiled it; filled before the
     * call. */
    uint32_t structSize;

    const char *registration; /* "G-EZBX" */
    const char *typeCode;     /* "A319" - the ICAO type designator */
    const char *typeName;     /* "Airbus A319-111" */
    const char *manufacturer; /* "Airbus" */
    const char *operatorName; /* "easyJet UK" */
    const char *country;      /* "United Kingdom" - country of registry */
} CascadeTrackInfo;

#define CASCADE_INFO_READY 1
#define CASCADE_INFO_PENDING 0  /* being looked up; ask again on a later frame */
#define CASCADE_INFO_MISSING (-1) /* not in this source - do not ask again */

typedef struct CascadeTrackInfoApi {
    /* sizeof(CascadeTrackInfoApi) as the PLUGIN compiled it. Checked. */
    uint32_t structSize;

    /* One instance. NULL on failure. */
    void *(*create)(void);

    /*
     * Offers what this source knows about track `id` of kind `kind`
     * (CASCADE_TRACK_*). Returns CASCADE_INFO_READY with `out` filled,
     * CASCADE_INFO_PENDING while a lookup is in flight, or
     * CASCADE_INFO_MISSING when this source has nothing and never will.
     * MUST NOT BLOCK - see above. On READY the host owns a borrow of the
     * strings until release_info.
     */
    int32_t (*get_info)(void *handle, const char *id, uint32_t kind,
                        CascadeTrackInfo *out);

    /* Returns a borrow taken by get_info. Called once per READY. */
    void (*release_info)(void *handle, const CascadeTrackInfo *info);

    /* Status text: same contract as CascadeDecoderApi::poll_text. Where a
     * plugin says it cannot reach its source. */
    int32_t (*poll_text)(void *handle, char *buf, size_t cap);

    void (*destroy)(void *handle);
} CascadeTrackInfoApi;

/* ---------------------------------------------------------------------------
 * CASCADE_CAP_TRACK_PHOTO (FoxSDR 0.99.98) - a photograph of the target, for
 * the details the user opened.
 *
 * A COMPANION TO CASCADE_CAP_TRACK_INFO, not a facility of its own: the table
 * has no create or destroy, and every call is made on the SAME handle the
 * track-info table's create() returned, so one plugin instance answers both
 * "who is it" and "what does it look like". A plugin declaring this bit
 * without CASCADE_CAP_TRACK_INFO is refused at load. Additive, like every bit
 * since ABI 3: a host that predates it ignores the bit and still uses the
 * plugin's track info.
 *
 * ASKED ONLY FOR WHAT THE USER OPENED. The host calls get_photo for a target
 * whose details are on screen - the details window, the rail's Target details
 * section - and never for every target on the map or from a hover. A photo
 * service is one more third party told what this receiver hears, and free
 * photo APIs are rationed; one request per target someone chose to look at is
 * what both can bear.
 *
 * THE PICTURE IS SHOWN, NOT KEPT. Photo services commonly allow display and
 * forbid storage (Planespotters.net's terms forbid writing an image to storage
 * or keeping it after it stops being displayed). The contract is shaped so a
 * plugin can keep terms like those:
 *   - get_photo answers PENDING while the plugin fetches. READY lends pixels
 *     the host copies into a texture at once and returns with release_photo,
 *     after which the plugin should free them;
 *   - the host keeps its copy only while that target's details stay on
 *     screen, and asks again - so the plugin fetches again - if they are
 *     opened again;
 *   - forget_photo(id) says the host has stopped showing `id`: drop anything
 *     fetched, or still being fetched, for it.
 *
 * CREDIT AND LINK ARE REQUIRED. A READY answer carries a non-empty `credit`,
 * drawn under the picture (e.g. "Photo: A. Smith / Planespotters.net"), and
 * an https `link` to the photo's own page, which the host opens UNCHANGED
 * when the picture is clicked. The host treats a READY answer lacking either
 * as MISSING: it will not show someone's photograph without saying whose it
 * is and where it came from.
 *
 * get_photo MUST NOT BLOCK, for the reason get_info must not.
 */

/* Pixels and strings are OWNED BY THE PLUGIN and borrowed by the host between
 * get_photo and release_photo, exactly as a tile's are. */
typedef struct CascadeTrackPhoto {
    /* sizeof(CascadeTrackPhoto) as the HOST compiled it; filled before the
     * call. */
    uint32_t structSize;

    uint32_t width;  /* 1..CASCADE_TRACK_PHOTO_MAX_DIM */
    uint32_t height; /* 1..CASCADE_TRACK_PHOTO_MAX_DIM */
    uint32_t format; /* CASCADE_IMAGE_RGB24 - the only format for now */
    uint32_t stride; /* bytes per row; >= width * 3 */
    const uint8_t *pixels;

    const char *credit; /* "Photo: A. Smith / Planespotters.net" - required */
    const char *link;   /* "https://..." - the photo's own page; required */
} CascadeTrackPhoto;

/* A thumbnail, not a poster: the host draws it inside a details panel. */
#define CASCADE_TRACK_PHOTO_MAX_DIM 1024u

#define CASCADE_PHOTO_READY 1
#define CASCADE_PHOTO_PENDING 0   /* being fetched; ask again on a later frame */
#define CASCADE_PHOTO_MISSING (-1) /* no photo of this target from this source */

typedef struct CascadeTrackPhotoApi {
    /* sizeof(CascadeTrackPhotoApi) as the PLUGIN compiled it. Checked. */
    uint32_t structSize;

    /*
     * Offers a photo of track `id` of kind `kind` (CASCADE_TRACK_*), on the
     * track-info handle. Returns CASCADE_PHOTO_READY with `out` filled,
     * CASCADE_PHOTO_PENDING while it is being fetched, or
     * CASCADE_PHOTO_MISSING when there is none. MUST NOT BLOCK. On READY the
     * host owns a borrow of the pixels and strings until release_photo.
     */
    int32_t (*get_photo)(void *handle, const char *id, uint32_t kind,
                         CascadeTrackPhoto *out);

    /* Returns a borrow taken by get_photo. Called once per READY. */
    void (*release_photo)(void *handle, const CascadeTrackPhoto *photo);

    /* The host has stopped showing `id`. Never called while a borrow for
     * `id` is outstanding. */
    void (*forget_photo)(void *handle, const char *id);
} CascadeTrackPhotoApi;

typedef struct CascadeHostClientApi {
    uint32_t structSize;

    /* Called ONCE, before any other capability's create(), with a table that
     * remains valid for as long as the plugin is loaded. The plugin should
     * store the pointer. A plugin that declares this capability but does not
     * need the table may ignore it; the host still calls.
     *
     * Declaring this capability is also how a plugin gets the HOST API LEVEL
     * 1 functions: they are members of this same table. There is no second
     * attach and no second bit - check host->structSize with CASCADE_HOST_HAS.
     *
     * The host may call attach again after a rescan or a source change; it
     * then passes THE SAME POINTER, so storing it once is correct. */
    void (*attach)(const CascadeHostApi *host);
} CascadeHostClientApi;

/* CASCADE_CAP_IMAGE_INPUT (FoxSDR 0.99.81). Additive: the image decoder
 * table and ABI version do not grow. Requires CASCADE_CAP_IMAGE_DECODER.
 * The host calls press on its GUI thread after a left press and release
 * inside the displayed picture, in native image coordinates (top-left 0,0).
 * Calls are serialized with the decoder lifecycle/process/poll calls.
 * There is no handle: this table targets the plugin's primary image session.
 * Return promptly; queue work for the decoder thread when needed. A plugin
 * may advertise clickable image controls only when get_state reports
 * CASCADE_STATE_IMAGE_INPUT. Older hosts ignore this optional capability.
 */
typedef struct CascadeImageInputApi {
    uint32_t structSize;
    void (*press)(uint32_t x, uint32_t y);
} CascadeImageInputApi;

typedef struct CascadeImageDecoderApi {
    /* sizeof(CascadeImageDecoderApi) as the PLUGIN compiled it. Checked
     * against the host's own sizeof; a mismatch disables THIS capability
     * only, not the whole plugin. */
    uint32_t structSize;

    /* CASCADE_INPUT_AUDIO or CASCADE_INPUT_IQ. */
    uint32_t inputKind;

    /* As the other tables: 0 means "any rate". Range-checked against the
     * AUDIO bounds when inputKind is CASCADE_INPUT_AUDIO and the IQ bounds
     * when it is CASCADE_INPUT_IQ. */
    double requiredRateHz;
    double preferredRateHz;

    /* Creates one instance. centerHz is the RF frequency at DC, and is 0 for
     * an audio-input decoder. NULL on failure. */
    void *(*create)(double rateHz, double centerHz);

    /* Consumes `frames` samples. For CASCADE_INPUT_AUDIO that is `frames`
     * real floats; for CASCADE_INPUT_IQ it is 2*frames floats interleaved
     * I,Q,I,Q,... - the same rule as CascadeIqDecoderApi. Borrowed pointer,
     * valid only for the call. Real-time thread: no blocking, no I/O, no
     * unbounded allocation. */
    void (*process)(void *handle, const float *samples, size_t frames);

    /* The receiver moved. MAY BE NULL if the decoder does not care; the host
     * checks before calling. */
    void (*retune)(void *handle, double centerHz);

    /*
     * Offers the newest image, if any. The host fills out->structSize before
     * the call and the plugin fills the rest. Returns 1 if an image was
     * written, 0 if none is pending (must be cheap - it is polled per frame),
     * negative if the decoder has failed permanently.
     *
     * On 1, the host owns a BORROW of out->pixels until it calls
     * release_image with the same image. The plugin must not free or rewrite
     * those bytes in the meantime; a decoder building the next frame into the
     * same buffer needs two buffers.
     */
    int32_t (*poll_image)(void *handle, CascadeImage *out);

    /* Returns a borrow taken by poll_image. Called exactly once per successful
     * poll_image, before destroy(). */
    void (*release_image)(void *handle, const CascadeImage *img);

    /* Status text: same contract as CascadeDecoderApi::poll_text. */
    int32_t (*poll_text)(void *handle, char *buf, size_t cap);

    /* Destroys an instance. Called once, after the last call of any other
     * function on that handle and after every image has been released. */
    void (*destroy)(void *handle);
} CascadeImageDecoderApi;

typedef struct CascadePluginDesc {
    /* sizeof(CascadePluginDesc) as the PLUGIN compiled it. Second guard,
     * after abiVersion: it catches a plugin built against an edited or
     * mismatched copy of this header that forgot to bump the version, and it
     * catches a 32/64-bit mixup. */
    uint32_t structSize;

    /* Must equal the host's CASCADE_PLUGIN_ABI_VERSION exactly. */
    uint32_t abiVersion;

    /* Short identifier shown in the UI, e.g. "POCSAG". Non-NULL, non-empty,
     * ASCII or UTF-8, no newlines. Static storage. */
    const char *name;

    /* The PLUGIN's own version string, e.g. "1.2.0". Non-NULL, non-empty. */
    const char *version;

    /* Author or organisation. Non-NULL (may be empty). */
    const char *author;

    /* SPDX identifier where possible ("MIT", "GPL-3.0-only", "Proprietary").
     * Non-NULL, non-empty; displayed verbatim by the host. */
    const char *licence;

    /* OR of CASCADE_CAP_* bits. Must be non-zero. Declaring several is legal
     * and expected of a plugin that ships, say, an audio POCSAG decoder and
     * an IQ ADS-B decoder in one module: each declared bit simply needs its
     * entry in the table below.
     *
     * Bits the host does not know are IGNORED rather than refused - see the
     * capability-bit comment above. This field is a fast filter; the table is
     * the authority, and a bit with no matching entry provides nothing. */
    uint32_t capabilities;

    /* Number of entries in `capabilityTables`. Must be non-zero, and is
     * bounded by the host at a small number - a descriptor claiming thousands
     * of tables is not a plugin this host should be walking. */
    uint32_t capabilityCount;

    /*
     * `capabilityCount` entries, static storage, non-NULL.
     *
     * REPLACES the per-capability pointers that versions 1 and 2 carried as
     * trailing struct members. Because the array is out of line, this struct
     * is now a fixed 56 bytes on every 64-bit target and stays that size no
     * matter how many capabilities are added later. That is the entire reason
     * version 3 is a breaking change: it is the change that makes further
     * breaking changes unnecessary.
     *
     * Duplicate entries for one capability are malformed; the host uses the
     * first and ignores the rest.
     */
    const CascadeCapabilityEntry *capabilityTables;
} CascadePluginDesc;

/*
 * Look up one capability's table. See CASCADE_HAVE_CAPABILITY_LOOKUP above.
 *
 * Header-only and static so it costs nothing and adds no link dependency
 * between a plugin and the host. Both sides use this, so "what counts as a
 * malformed entry" has exactly one definition:
 *
 *   - an entry whose capability field is not EXACTLY the requested bit is
 *     skipped (including an entry with several bits set, which would leave
 *     the reader unable to know which table type it holds);
 *   - a NULL table is skipped;
 *   - the first match wins, so a duplicate is ignored rather than being an
 *     error - listing a capability twice is odd, but refusing to load over it
 *     would help nobody.
 *
 * The count is clamped so a corrupt capabilityCount cannot walk off the array.
 */
#define CASCADE_MAX_CAPABILITY_ENTRIES 32u

static inline const void *cascade_plugin_capability(const CascadePluginDesc *desc,
                                                    uint32_t capability) {
    uint32_t n;
    uint32_t i;
    if (desc == NULL || desc->capabilityTables == NULL || capability == 0u) {
        return NULL;
    }
    /* Exactly one bit, or the request itself is meaningless. */
    if ((capability & (capability - 1u)) != 0u) {
        return NULL;
    }
    n = desc->capabilityCount;
    if (n > CASCADE_MAX_CAPABILITY_ENTRIES) {
        n = CASCADE_MAX_CAPABILITY_ENTRIES;
    }
    for (i = 0; i < n; ++i) {
        if (desc->capabilityTables[i].capability == capability &&
            desc->capabilityTables[i].table != NULL) {
            return desc->capabilityTables[i].table;
        }
    }
    return NULL;
}

/*
 * Typed conveniences over the lookup above - one per capability this header
 * defines. These are what calling code should use: they read as well as the
 * old `desc->iqDecoder` did, and they put the cast in exactly one place
 * instead of at every call site, where a wrong one would compile silently and
 * reinterpret an unrelated table.
 *
 * Each returns NULL when the plugin does not provide that capability, so the
 * null check callers already had around the old member still works unchanged.
 * NOTE they do NOT check the table's structSize; the host does that during
 * validation, and a plugin's own test should do it explicitly so a mismatch is
 * reported as itself rather than as a missing table.
 */
static inline const CascadeDecoderApi *cascade_plugin_audio_decoder(
    const CascadePluginDesc *desc) {
    return (const CascadeDecoderApi *)cascade_plugin_capability(desc, CASCADE_CAP_DECODER);
}

static inline const CascadeIqDecoderApi *cascade_plugin_iq_decoder(
    const CascadePluginDesc *desc) {
    return (const CascadeIqDecoderApi *)cascade_plugin_capability(desc, CASCADE_CAP_IQ_DECODER);
}

static inline const CascadeImageDecoderApi *cascade_plugin_image_decoder(
    const CascadePluginDesc *desc) {
    return (const CascadeImageDecoderApi *)cascade_plugin_capability(desc,
                                                                     CASCADE_CAP_IMAGE_DECODER);
}

static inline const CascadeImageInputApi *cascade_plugin_image_input(
    const CascadePluginDesc *desc) {
    return (const CascadeImageInputApi *)cascade_plugin_capability(desc, CASCADE_CAP_IMAGE_INPUT);
}

static inline const CascadeTrackSourceApi *cascade_plugin_track_source(
    const CascadePluginDesc *desc) {
    return (const CascadeTrackSourceApi *)cascade_plugin_capability(desc,
                                                                    CASCADE_CAP_TRACK_SOURCE);
}

static inline const CascadeTrackExtraApi *cascade_plugin_track_extra(
    const CascadePluginDesc *desc) {
    return (const CascadeTrackExtraApi *)cascade_plugin_capability(desc, CASCADE_CAP_TRACK_EXTRA);
}

static inline const CascadeBasemapApi *cascade_plugin_basemap(
    const CascadePluginDesc *desc) {
    return (const CascadeBasemapApi *)cascade_plugin_capability(desc, CASCADE_CAP_BASEMAP);
}

static inline const CascadeTrackInfoApi *cascade_plugin_track_info(
    const CascadePluginDesc *desc) {
    return (const CascadeTrackInfoApi *)cascade_plugin_capability(desc,
                                                                  CASCADE_CAP_TRACK_INFO);
}

static inline const CascadeTrackPhotoApi *cascade_plugin_track_photo(
    const CascadePluginDesc *desc) {
    return (const CascadeTrackPhotoApi *)cascade_plugin_capability(desc,
                                                                   CASCADE_CAP_TRACK_PHOTO);
}

static inline const CascadeSettingChoicesApi *cascade_plugin_setting_choices(
    const CascadePluginDesc *desc) {
    return (const CascadeSettingChoicesApi *)cascade_plugin_capability(desc, CASCADE_CAP_SETTING_CHOICES);
}

static inline const CascadeNoticesApi *cascade_plugin_notices(
    const CascadePluginDesc *desc) {
    return (const CascadeNoticesApi *)cascade_plugin_capability(desc, CASCADE_CAP_NOTICES);
}

static inline const CascadePresetApi *cascade_plugin_preset(
    const CascadePluginDesc *desc) {
    return (const CascadePresetApi *)cascade_plugin_capability(desc, CASCADE_CAP_PRESET);
}

static inline const CascadePanelApi *cascade_plugin_panel(const CascadePluginDesc *desc) {
    return (const CascadePanelApi *)cascade_plugin_capability(desc, CASCADE_CAP_PANEL);
}

static inline const CascadeInstrumentApi *cascade_plugin_instrument(
    const CascadePluginDesc *desc) {
    return (const CascadeInstrumentApi *)cascade_plugin_capability(desc,
                                                                   CASCADE_CAP_INSTRUMENT);
}

static inline const CascadeAudioOutApi *cascade_plugin_audio_out(
    const CascadePluginDesc *desc) {
    return (const CascadeAudioOutApi *)cascade_plugin_capability(desc, CASCADE_CAP_AUDIO_OUT);
}

static inline const CascadeAudioProcessorApi *cascade_plugin_audio_processor(
    const CascadePluginDesc *desc) {
    return (const CascadeAudioProcessorApi *)cascade_plugin_capability(
        desc, CASCADE_CAP_AUDIO_PROCESSOR);
}

static inline const CascadeHostClientApi *cascade_plugin_host_client(
    const CascadePluginDesc *desc) {
    return (const CascadeHostClientApi *)cascade_plugin_capability(desc,
                                                                   CASCADE_CAP_HOST_CLIENT);
}

static inline const CascadeSettingsUiApi *cascade_plugin_settings_ui(
    const CascadePluginDesc *desc) {
    return (const CascadeSettingsUiApi *)cascade_plugin_capability(desc,
                                                                   CASCADE_CAP_SETTINGS_UI);
}

/*
 * The entry point. The host calls:
 *
 *     const CascadePluginDesc *d = cascade_plugin_query(CASCADE_PLUGIN_ABI_VERSION);
 *
 * Return a pointer to a static descriptor, or NULL if the plugin cannot
 * support this host (typically hostAbiVersion != the version it was built
 * against). Returning NULL is the polite refusal; the host records it as
 * "plugin declined" and moves on. Returning a descriptor whose abiVersion
 * disagrees with the host is refused too - the host does not trust the
 * plugin's own compatibility judgement, it checks.
 *
 * Must not throw. Must not have side effects beyond initialising the
 * plugin's own static data; in particular do not start threads or open
 * devices here - that belongs in create().
 */
typedef const CascadePluginDesc *(*CascadePluginQueryFn)(uint32_t hostAbiVersion);

/* The prototype is declared only when BUILDING a plugin, so that including
 * this header in the host (or in a tool) never declares a dllexport symbol
 * the includer does not define. */
#if defined(CASCADE_PLUGIN_BUILD)
CASCADE_PLUGIN_EXPORT const CascadePluginDesc *cascade_plugin_query(uint32_t hostAbiVersion);
#endif

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* CASCADE_PLUGIN_ABI_H */
