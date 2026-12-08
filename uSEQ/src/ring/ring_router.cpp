#include "ring_router.h"

#include "ring_node.h"

#include <cstdio>
#include <cstring>

namespace ring
{

namespace
{

bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == ','; }
bool is_open(char c) { return c == '(' || c == '[' || c == '{'; }
bool is_close(char c) { return c == ')' || c == ']' || c == '}'; }
bool is_delim(char c) { return is_space(c) || is_open(c) || is_close(c) || c == '"' || c == ';'; }

bool head_is(const char* head, size_t n, const char* word)
{
    return std::strlen(word) == n && std::memcmp(head, word, n) == 0;
}

// Skip whitespace and comments from i; returns the new index.
size_t skip_blank(const char* t, size_t len, size_t i)
{
    while (i < len)
    {
        if (is_space(t[i]))
            i++;
        else if (t[i] == ';')
        {
            while (i < len && t[i] != '\n')
                i++;
        }
        else
            break;
    }
    return i;
}

// End (exclusive) of the form starting at i; sets *bad on unbalanced input.
size_t form_end(const char* t, size_t len, size_t i, bool* bad)
{
    if (is_open(t[i]))
    {
        int depth = 0;
        while (i < len)
        {
            const char c = t[i];
            if (c == '"')
            {
                i++;
                while (i < len && t[i] != '"')
                    i += (t[i] == '\\' && i + 1 < len) ? 2 : 1;
                i++;
                continue;
            }
            if (c == ';')
            {
                while (i < len && t[i] != '\n')
                    i++;
                continue;
            }
            if (is_open(c))
                depth++;
            else if (is_close(c) && --depth == 0)
                return i + 1;
            i++;
        }
        *bad = true;
        return len;
    }
    if (t[i] == '"')
    {
        i++;
        while (i < len && t[i] != '"')
            i += (t[i] == '\\' && i + 1 < len) ? 2 : 1;
        if (i >= len)
            *bad = true;
        return i < len ? i + 1 : len;
    }
    if (is_close(t[i]))
    {
        *bad = true;
        return i + 1;
    }
    while (i < len && !is_delim(t[i]))
        i++;
    return i;
}

// Route one form (offset/length in `text`); appends to out.
void route_form(const char* text, uint16_t off, uint16_t len, const MapEntry* map,
                int map_size, RoutedForm* out, size_t max, size_t& n, bool allow_split);

void push(RoutedForm* out, size_t max, size_t& n, const RoutedForm& f)
{
    if (n < max)
        out[n++] = f;
}

void route_form(const char* text, uint16_t off, uint16_t len, const MapEntry* map,
                int map_size, RoutedForm* out, size_t max, size_t& n, bool allow_split)
{
    RoutedForm f;
    f.offset = off;
    f.length = len;

    size_t hl;
    const char* head = form_head(text + off, len, &hl);
    if (hl == 0)
    {
        push(out, max, n, f);
        return;
    }

    char kind;
    int number;
    if (parse_output_name(head, hl, &kind, &number))
    {
        if (number <= 8)
        {
            push(out, max, n, f);
            return;
        }
        const MapEntry* owner = nullptr;
        for (int i = 0; i < map_size; i++)
        {
            const MapEntry& e = map[i];
            // Mini8o expanders have CV outputs only.
            if (kind == 'a' && !e.clash && e.first != 0 && number >= e.first &&
                number < e.first + e.count)
                owner = &e;
        }
        if (owner)
        {
            f.where = Destination::Expander;
            f.uid   = owner->uid;
        }
        else
        {
            f.where = Destination::Error;
            std::snprintf(f.message, sizeof(f.message), "No module owns %c%d", kind, number);
            f.suggestion = "Try: (expanders) to see which outputs each expander has";
        }
        push(out, max, n, f);
        return;
    }

    if (is_shared_definition(head, hl))
    {
        f.where = Destination::Everyone;
        push(out, max, n, f);
        return;
    }
    if (head_is(head, hl, "expanders") || head_is(head, hl, "expander-range"))
    {
        f.where = Destination::Command;
        push(out, max, n, f);
        return;
    }

    if (allow_split && head_is(head, hl, "do"))
    {
        // Split only if some child is for an expander.
        uint16_t offs[64], lens[64];
        const char* body = head + hl;
        const size_t body_off = size_t(body - text);
        const size_t body_len = off + len - 1 - body_off; // before the closing bracket
        bool bad = false;
        const size_t k = split_forms(text + body_off, body_len, offs, lens, 64, &bad);
        bool remote = false;
        for (size_t i = 0; i < k && !bad; i++)
        {
            size_t chl;
            const char* ch = form_head(text + body_off + offs[i], lens[i], &chl);
            char ck;
            int cn;
            if (chl && parse_output_name(ch, chl, &ck, &cn) && cn > 8)
                remote = true;
        }
        if (remote && !bad && k < 64)
        {
            for (size_t i = 0; i < k; i++)
                route_form(text, uint16_t(body_off + offs[i]), lens[i], map, map_size, out,
                           max, n, false);
            return;
        }
    }
    push(out, max, n, f);
}

} // namespace

size_t split_forms(const char* text, size_t length, uint16_t* offsets, uint16_t* lengths,
                   size_t max, bool* unbalanced)
{
    bool bad = false;
    size_t n = 0;
    size_t i = skip_blank(text, length, 0);
    while (i < length)
    {
        const size_t end = form_end(text, length, i, &bad);
        if (n < max)
        {
            offsets[n] = uint16_t(i);
            lengths[n] = uint16_t(end - i);
        }
        n++;
        i = skip_blank(text, length, end);
    }
    if (unbalanced)
        *unbalanced = bad;
    return n < max ? n : max;
}

const char* form_head(const char* form, size_t length, size_t* head_length,
                      size_t* head_offset)
{
    *head_length = 0;
    if (length == 0 || form[0] != '(')
        return form;
    size_t i = skip_blank(form, length, 1);
    const size_t start = i;
    while (i < length && !is_delim(form[i]))
        i++;
    *head_length = i - start;
    if (head_offset)
        *head_offset = start;
    return form + start;
}

bool parse_output_name(const char* s, size_t length, char* kind, int* number)
{
    if (length < 2 || length > 4 || (s[0] != 'a' && s[0] != 'd' && s[0] != 's'))
        return false;
    if (s[1] < '1' || s[1] > '9')
        return false;
    int v = 0;
    for (size_t i = 1; i < length; i++)
    {
        if (s[i] < '0' || s[i] > '9')
            return false;
        v = v * 10 + (s[i] - '0');
    }
    if (v > 255)
        return false;
    *kind   = s[0];
    *number = v;
    return true;
}

bool is_shared_definition(const char* head, size_t n)
{
    static const char* const kShared[] = {
        "define", "def",  "defn",    "defun",        "defs",       "defstate",
        "set",    "unassign", "set-bpm", "set-time-sig", "useq-clear",
    };
    for (const char* w : kShared)
        if (head_is(head, n, w))
            return true;
    return false;
}

size_t route(const char* text, size_t length, const MapEntry* map, int map_size,
             RoutedForm* out, size_t max)
{
    uint16_t offs[64], lens[64];
    bool bad = false;
    const size_t k = split_forms(text, length, offs, lens, 64, &bad);
    size_t n = 0;
    if (bad || k == 64)
    {
        // Leave broken or very long input to the main module's compiler,
        // which reports the problem properly.
        RoutedForm f;
        f.offset = 0;
        f.length = uint16_t(length);
        push(out, max, n, f);
        return n;
    }
    for (size_t i = 0; i < k; i++)
        route_form(text, offs[i], lens[i], map, map_size, out, max, n, true);
    return n;
}

size_t localise_output_head(const char* in, size_t length, uint8_t first, uint8_t count,
                            char* out, size_t capacity, size_t* head_end, int* delta)
{
    *delta    = 0;
    *head_end = 0;
    size_t hl, ho = 0;
    const char* head = form_head(in, length, &hl, &ho);
    char kind;
    int number;
    if (capacity == 0)
        return 0;
    if (hl && parse_output_name(head, hl, &kind, &number) && first != 0 &&
        number >= first && number < first + count)
    {
        char local[8];
        const int ln = std::snprintf(local, sizeof(local), "%c%d", kind, number - first + 1);
        const size_t total = length - hl + size_t(ln);
        if (total + 1 > capacity)
            return 0;
        std::memcpy(out, in, ho);
        std::memcpy(out + ho, local, size_t(ln));
        std::memcpy(out + ho + ln, in + ho + hl, length - ho - hl);
        out[total] = 0;
        *head_end  = ho + size_t(ln);
        *delta     = int(hl) - ln;
        return total;
    }
    const size_t n = length < capacity - 1 ? length : capacity - 1;
    std::memcpy(out, in, n);
    out[n] = 0;
    return n;
}

} // namespace ring
