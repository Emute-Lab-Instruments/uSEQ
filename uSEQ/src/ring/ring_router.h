#ifndef RING_ROUTER_H
#define RING_ROUTER_H

// Decides where each piece of code typed into the editor runs, on a main
// module with expanders (vcv/docs/mini8o-expander-plan.md, section 4.3).
//
//   (a1 ...) - (a8 ...), d1-d8, s1-s8   -> the main module
//   (a9 ...) and up                     -> the expander that owns that output
//   define, defn, set-bpm, ...          -> every module
//   (expanders), (expander-range ...)   -> ring commands, main module
//   anything else                       -> the main module
//
// The text is split into top-level forms, keeping each form's position so
// errors reported by an expander can be placed in the original text. A
// top-level (do ...) is split into its children when any of them is for an
// expander.

#include <cstddef>
#include <cstdint>

namespace ring
{

struct MapEntry;

enum class Destination : uint8_t
{
    Main,      // run here only
    Everyone,  // run here and on every expander
    Expander,  // run on one expander (uid)
    Command,   // a ring command for the main module
    Error,     // can't be routed (message set)
};

struct RoutedForm
{
    Destination where = Destination::Main;
    uint32_t uid      = 0;
    uint16_t offset   = 0; // in the original text
    uint16_t length   = 0;
    char message[64]  = {};
    const char* suggestion = nullptr;
};

// Top-level forms of `text` as (offset, length) pairs. Comments (`;` to end
// of line) and whitespace between forms are skipped. Returns the count, at
// most `max`; sets `unbalanced` if brackets don't match.
size_t split_forms(const char* text, size_t length, uint16_t* offsets, uint16_t* lengths,
                   size_t max, bool* unbalanced = nullptr);

// The head symbol of a list form "(head ...)": pointer and length, or
// length 0 if the form is not a list or has no symbol head.
const char* form_head(const char* form, size_t length, size_t* head_length,
                      size_t* head_offset = nullptr);

// "a12" -> kind 'a', number 12. False for anything else.
bool parse_output_name(const char* s, size_t length, char* kind, int* number);

// True for forms that change definitions and so run on every module.
bool is_shared_definition(const char* head, size_t length);

// Route `text`. `map` is the main module's ring map. Returns the number of
// forms written to `out` (at most `max`).
size_t route(const char* text, size_t length, const MapEntry* map, int map_size,
             RoutedForm* out, size_t max);

// On an expander: rewrite the head of "(a10 ...)" to the local name "(a2 ...)"
// for an expander whose range starts at `first`. Writes the result to `out`
// (0-terminated) and sets `head_end` (position just after the head in the
// rewritten text) and `delta` (original length minus new length of the head).
// Forms whose head isn't an output in range are copied unchanged (delta 0).
size_t localise_output_head(const char* in, size_t length, uint8_t first, uint8_t count,
                            char* out, size_t capacity, size_t* head_end, int* delta);

} // namespace ring

#endif // RING_ROUTER_H
