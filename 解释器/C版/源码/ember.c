/*
 * Ember 1.0 — a declarative domain language and a UI description language.
 *
 * Source is written with Japanese keywords.  A program can declare scenes with
 * `場面`, build a widget tree out of ordinary tuples, and let the built-in
 * Ember Browser measure and paint that tree.  The browser is self-drawn: it
 * owns the canvas, layout, hit testing, scrolling and text cursor.  There is
 * no HTML, CSS, JavaScript, WebView or native widget tree involved.
 *
 * The language runtime, the immediate-mode canvas, the macOS window shell and
 * the optional HTTP service all live in this single C11 translation unit.  The
 * only system dependencies are Cocoa / Core Graphics / CoreText / ImageIO for
 * the window, glyphs and PNG capture.
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>
#include <time.h>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <ImageIO/ImageIO.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <mach-o/dyld.h>
#endif

#define EMBER_PORT 8132
#define MAX_CALL_DEPTH 3000
#define MAX_RANGE_ITEMS 1000000

/* ------------------------------------------------------------------------- */
/* Small utilities                                                           */
/* ------------------------------------------------------------------------- */

static void die_oom(void) {
    fputs("Ember error: out of memory\n", stderr);
    exit(2);
}

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) die_oom();
    return p;
}

static void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) die_oom();
    return q;
}

static char *xstrdup(const char *s) {
    size_t n = strlen(s);
    char *p = xmalloc(n + 1);
    memcpy(p, s, n + 1);
    return p;
}

static void ensure_locale(void) {
    static int ready = 0;
    if (ready) return;
    ready = 1;
    if (setlocale(LC_CTYPE, "en_US.UTF-8") ||
        setlocale(LC_CTYPE, "UTF-8") ||
        setlocale(LC_CTYPE, "C.UTF-8")) {
        return;
    }
    (void)setlocale(LC_CTYPE, "");
}

static void dot_locale_only(void) {
    /* Keep LC_NUMERIC in the C locale so strtod() always uses '.'. */
    (void)setlocale(LC_NUMERIC, "C");
}

/* ------------------------------------------------------------------------- */
/* Arena: every AST/value for one evaluation is released in one step.        */
/* ------------------------------------------------------------------------- */

typedef struct ArenaBlock {
    struct ArenaBlock *next;
    max_align_t aligner;
    unsigned char data[];
} ArenaBlock;

typedef struct {
    ArenaBlock *head;
} Arena;

static void arena_init(Arena *a) { a->head = NULL; }

static void arena_free(Arena *a) {
    ArenaBlock *b = a->head;
    while (b) {
        ArenaBlock *next = b->next;
        free(b);
        b = next;
    }
    a->head = NULL;
}

static void *arena_alloc(Arena *a, size_t n) {
    if (n == 0) n = 1;
    if (n > SIZE_MAX - sizeof(ArenaBlock)) die_oom();
    ArenaBlock *b = xmalloc(sizeof(ArenaBlock) + n);
    b->next = a->head;
    a->head = b;
    return b->data;
}

static void *arena_calloc(Arena *a, size_t n) {
    void *p = arena_alloc(a, n);
    memset(p, 0, n);
    return p;
}

static char *arena_strndup(Arena *a, const char *s, size_t n) {
    char *p = arena_alloc(a, n + 1);
    if (n) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static void *arena_grow(Arena *a, const void *old, size_t old_n,
                        size_t new_cap, size_t elem_size) {
    void *p = arena_alloc(a, new_cap * elem_size);
    if (old_n) memcpy(p, old, old_n * elem_size);
    return p;
}

/* ------------------------------------------------------------------------- */
/* Growable byte buffer                                                      */
/* ------------------------------------------------------------------------- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} Buf;

static void buf_init(Buf *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void buf_reserve(Buf *b, size_t extra) {
    if (extra > SIZE_MAX - b->len - 1) die_oom();
    size_t need = b->len + extra + 1;
    if (need <= b->cap) return;
    size_t cap = b->cap ? b->cap : 128;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    b->data = xrealloc(b->data, cap);
    b->cap = cap;
}

static void buf_put(Buf *b, const void *p, size_t n) {
    if (!n) return;
    buf_reserve(b, n);
    memcpy(b->data + b->len, p, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void buf_puts(Buf *b, const char *s) { buf_put(b, s, strlen(s)); }

static void buf_putc(Buf *b, char c) { buf_put(b, &c, 1); }

static void buf_put_cp(Buf *b, uint32_t cp) {
    char out[4];
    size_t n = 0;
    if (cp < 0x80) {
        out[n++] = (char)cp;
    } else if (cp < 0x800) {
        out[n++] = (char)(0xC0 | (cp >> 6));
        out[n++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out[n++] = (char)(0xE0 | (cp >> 12));
        out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[n++] = (char)(0x80 | (cp & 0x3F));
    } else {
        out[n++] = (char)(0xF0 | (cp >> 18));
        out[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[n++] = (char)(0x80 | (cp & 0x3F));
    }
    buf_put(b, out, n);
}

static void buf_printf(Buf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (n < 0) {
        va_end(ap);
        return;
    }
    buf_reserve(b, (size_t)n);
    (void)vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap);
    b->len += (size_t)n;
    va_end(ap);
}

static void buf_free(Buf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static char *buf_steal(Buf *b) {
    if (!b->data) {
        b->data = xstrdup("");
        b->cap = 1;
    }
    char *p = b->data;
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    return p;
}

/* ------------------------------------------------------------------------- */
/* UTF-8                                                                     */
/* ------------------------------------------------------------------------- */

static bool utf8_decode(const unsigned char *s, size_t len, size_t *index,
                        uint32_t *out) {
    size_t i = *index;
    if (i >= len) return false;
    unsigned char c = s[i];
    uint32_t cp;
    size_t need;

    if (c < 0x80) {
        *out = c;
        *index = i + 1;
        return true;
    } else if ((c & 0xE0) == 0xC0) {
        cp = c & 0x1F;
        need = 2;
    } else if ((c & 0xF0) == 0xE0) {
        cp = c & 0x0F;
        need = 3;
    } else if ((c & 0xF8) == 0xF0) {
        cp = c & 0x07;
        need = 4;
    } else {
        return false;
    }
    if (i + need > len) return false;
    for (size_t k = 1; k < need; k++) {
        unsigned char cc = s[i + k];
        if ((cc & 0xC0) != 0x80) return false;
        cp = (cp << 6) | (uint32_t)(cc & 0x3F);
    }
    if ((need == 2 && cp < 0x80) || (need == 3 && cp < 0x800) ||
        (need == 4 && cp < 0x10000) || cp > 0x10FFFF ||
        (cp >= 0xD800 && cp <= 0xDFFF)) {
        return false;
    }
    *out = cp;
    *index = i + need;
    return true;
}

static size_t utf8_count(const char *s, size_t len) {
    size_t i = 0;
    size_t count = 0;
    while (i < len) {
        size_t before = i;
        uint32_t cp;
        if (!utf8_decode((const unsigned char *)s, len, &i, &cp)) {
            i = before + 1;
        }
        count++;
    }
    return count;
}

static bool utf8_is_alpha(uint32_t cp) {
    if (cp < 0x80) return isalpha((int)cp) != 0;
    ensure_locale();
    return iswalpha((wint_t)cp) != 0;
}

static bool utf8_is_alnum(uint32_t cp) {
    if (cp < 0x80) return isalnum((int)cp) != 0;
    ensure_locale();
    return iswalnum((wint_t)cp) != 0;
}

/* ------------------------------------------------------------------------- */
/* Language errors                                                           */
/* ------------------------------------------------------------------------- */

typedef struct {
    int line;
    char msg[1024];
} EmberError;

static void err_set(EmberError *err, int line, const char *fmt, ...) {
    if (!err) return;
    err->line = line < 1 ? 1 : line;
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(err->msg, sizeof(err->msg), fmt, ap);
    va_end(ap);
}

static void err_render(const EmberError *err, Buf *out) {
    buf_printf(out, "Ember error [line %d]: %s", err->line, err->msg);
}

/* ------------------------------------------------------------------------- */
/* Lexer                                                                     */
/* ------------------------------------------------------------------------- */

typedef enum {
    TK_INT,
    TK_FLOAT,
    TK_STR,
    TK_IDENT,
    TK_TRUE,
    TK_FALSE,
    TK_NIL,
    TK_LET,
    TK_SCENE,
    TK_REC,
    TK_IN,
    TK_FUN,
    TK_MATCH,
    TK_WITH,
    TK_WHEN,
    TK_IF,
    TK_THEN,
    TK_ELSE,
    TK_NOT,
    TK_PLUS,
    TK_MINUS,
    TK_STAR,
    TK_SLASH,
    TK_PERCENT,
    TK_POW,
    TK_CARET,
    TK_EQ,
    TK_NE,
    TK_LT,
    TK_LE,
    TK_GT,
    TK_GE,
    TK_CONS,
    TK_AND,
    TK_OR,
    TK_ARROW,
    TK_PIPE,
    TK_LPAREN,
    TK_RPAREN,
    TK_LBRACKET,
    TK_RBRACKET,
    TK_COMMA,
    TK_EOF
} TokKind;

typedef struct {
    TokKind kind;
    int line;
    long long integer;
    double number;
    const char *text;
    size_t text_len;
} Token;

typedef struct {
    Token *items;
    size_t len;
    size_t cap;
} TokVec;

static void tokvec_push(TokVec *v, Token t) {
    if (v->len == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 64;
        v->items = xrealloc(v->items, v->cap * sizeof(Token));
    }
    v->items[v->len++] = t;
}

static bool word_equals(const char *s, size_t n, const char *lit) {
    size_t m = strlen(lit);
    return n == m && memcmp(s, lit, n) == 0;
}

static TokKind keyword_kind(const char *s, size_t n) {
    if (word_equals(s, n, "束縛")) return TK_LET;
    if (word_equals(s, n, "場面")) return TK_SCENE;
    if (word_equals(s, n, "再帰")) return TK_REC;
    if (word_equals(s, n, "にて")) return TK_IN;
    if (word_equals(s, n, "関数")) return TK_FUN;
    if (word_equals(s, n, "一致")) return TK_MATCH;
    if (word_equals(s, n, "対象")) return TK_WITH;
    if (word_equals(s, n, "但し")) return TK_WHEN;
    if (word_equals(s, n, "もし")) return TK_IF;
    if (word_equals(s, n, "ならば")) return TK_THEN;
    if (word_equals(s, n, "そうでなければ")) return TK_ELSE;
    if (word_equals(s, n, "否定")) return TK_NOT;
    if (word_equals(s, n, "真")) return TK_TRUE;
    if (word_equals(s, n, "偽")) return TK_FALSE;
    if (word_equals(s, n, "無")) return TK_NIL;
    return TK_IDENT;
}

static void float_to_buf(Buf *out, double f);

static void token_symbol(const Token *t, Buf *out) {
    switch (t->kind) {
        case TK_INT: buf_puts(out, "integer"); break;
        case TK_FLOAT: buf_puts(out, "number"); break;
        case TK_STR: buf_puts(out, "string"); break;
        case TK_IDENT: buf_puts(out, "identifier"); break;
        case TK_TRUE: buf_puts(out, "真"); break;
        case TK_FALSE: buf_puts(out, "偽"); break;
        case TK_NIL: buf_puts(out, "無"); break;
        case TK_LET: buf_puts(out, "束縛"); break;
        case TK_SCENE: buf_puts(out, "場面"); break;
        case TK_REC: buf_puts(out, "再帰"); break;
        case TK_IN: buf_puts(out, "にて"); break;
        case TK_FUN: buf_puts(out, "関数"); break;
        case TK_MATCH: buf_puts(out, "一致"); break;
        case TK_WITH: buf_puts(out, "対象"); break;
        case TK_WHEN: buf_puts(out, "但し"); break;
        case TK_IF: buf_puts(out, "もし"); break;
        case TK_THEN: buf_puts(out, "ならば"); break;
        case TK_ELSE: buf_puts(out, "そうでなければ"); break;
        case TK_NOT: buf_puts(out, "否定"); break;
        case TK_PLUS: buf_puts(out, "+"); break;
        case TK_MINUS: buf_puts(out, "-"); break;
        case TK_STAR: buf_puts(out, "*"); break;
        case TK_SLASH: buf_puts(out, "/"); break;
        case TK_PERCENT: buf_puts(out, "%"); break;
        case TK_POW: buf_puts(out, "**"); break;
        case TK_CARET: buf_puts(out, "^"); break;
        case TK_EQ: buf_puts(out, "="); break;
        case TK_NE: buf_puts(out, "<>"); break;
        case TK_LT: buf_puts(out, "<"); break;
        case TK_LE: buf_puts(out, "<="); break;
        case TK_GT: buf_puts(out, ">"); break;
        case TK_GE: buf_puts(out, ">="); break;
        case TK_CONS: buf_puts(out, "::"); break;
        case TK_AND: buf_puts(out, "&&"); break;
        case TK_OR: buf_puts(out, "||"); break;
        case TK_ARROW: buf_puts(out, "->"); break;
        case TK_PIPE: buf_puts(out, "|"); break;
        case TK_LPAREN: buf_puts(out, "("); break;
        case TK_RPAREN: buf_puts(out, ")"); break;
        case TK_LBRACKET: buf_puts(out, "["); break;
        case TK_RBRACKET: buf_puts(out, "]"); break;
        case TK_COMMA: buf_puts(out, ","); break;
        case TK_EOF: buf_puts(out, "end of input"); break;
    }
}

static void token_desc(const Token *t, Buf *out) {
    switch (t->kind) {
        case TK_INT:
            buf_printf(out, "integer `%lld`", t->integer);
            break;
        case TK_FLOAT:
            buf_puts(out, "number `");
            float_to_buf(out, t->number);
            buf_putc(out, '`');
            break;
        case TK_STR:
            buf_puts(out, "a string literal");
            break;
        case TK_IDENT:
            buf_puts(out, "identifier `");
            buf_put(out, t->text, t->text_len);
            buf_putc(out, '`');
            break;
        case TK_EOF:
            buf_puts(out, "end of input");
            break;
        default:
            buf_putc(out, '`');
            token_symbol(t, out);
            buf_putc(out, '`');
            break;
    }
}

static bool lex_source(Arena *arena, const char *src, size_t len,
                       Token **out_tokens, size_t *out_count,
                       EmberError *err) {
    ensure_locale();
    dot_locale_only();

    const unsigned char *s = (const unsigned char *)src;
    TokVec toks = {0};
    size_t i = 0;
    int line = 1;

    while (i < len) {
        unsigned char c = s[i];

        if (c == '\n') {
            line++;
            i++;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r') {
            i++;
            continue;
        }

        if (c == '(' && i + 1 < len && s[i + 1] == '*') {
            int start_line = line;
            size_t depth = 1;
            i += 2;
            while (i < len && depth > 0) {
                if (s[i] == '\n') {
                    line++;
                    i++;
                } else if (s[i] == '(' && i + 1 < len && s[i + 1] == '*') {
                    depth++;
                    i += 2;
                } else if (s[i] == '*' && i + 1 < len && s[i + 1] == ')') {
                    depth--;
                    i += 2;
                } else {
                    i++;
                }
            }
            if (depth > 0) {
                err_set(err, start_line, "unterminated comment `(* ... *)`");
                free(toks.items);
                return false;
            }
            continue;
        }

        if (c >= '0' && c <= '9') {
            size_t start = i;
            while (i < len && s[i] >= '0' && s[i] <= '9') i++;
            bool is_float = false;
            if (i + 1 < len && s[i] == '.' && s[i + 1] >= '0' && s[i + 1] <= '9') {
                is_float = true;
                i++;
                while (i < len && s[i] >= '0' && s[i] <= '9') i++;
            }
            Token t = {0};
            t.line = line;
            if (is_float) {
                char *text = arena_strndup(arena, src + start, i - start);
                errno = 0;
                char *endp = NULL;
                double v = strtod(text, &endp);
                if (endp == text || *endp != '\0') {
                    err_set(err, line, "invalid number `%s`", text);
                    free(toks.items);
                    return false;
                }
                t.kind = TK_FLOAT;
                t.number = v;
                tokvec_push(&toks, t);
            } else {
                unsigned long long acc = 0;
                bool overflow = false;
                for (size_t k = start; k < i; k++) {
                    unsigned d = (unsigned)(s[k] - '0');
                    if (acc > (unsigned long long)LLONG_MAX / 10ULL ||
                        (acc == (unsigned long long)LLONG_MAX / 10ULL &&
                         d > (unsigned)(LLONG_MAX % 10))) {
                        overflow = true;
                    }
                    acc = acc * 10ULL + d;
                }
                if (overflow) {
                    char *text = arena_strndup(arena, src + start, i - start);
                    err_set(err, line, "integer literal `%s` is out of range", text);
                    free(toks.items);
                    return false;
                }
                t.kind = TK_INT;
                t.integer = (long long)acc;
                tokvec_push(&toks, t);
            }
            continue;
        }

        uint32_t cp = 0;
        size_t next = i;
        if (!utf8_decode(s, len, &next, &cp)) {
            err_set(err, line, "unexpected character `%c`", (int)c);
            free(toks.items);
            return false;
        }

        if (cp == '_' || utf8_is_alpha(cp)) {
            size_t start = i;
            i = next;
            while (i < len) {
                size_t probe = i;
                uint32_t wc = 0;
                if (!utf8_decode(s, len, &probe, &wc)) break;
                if (wc == '_' || utf8_is_alnum(wc)) {
                    i = probe;
                } else {
                    break;
                }
            }
            char *word = arena_strndup(arena, src + start, i - start);
            TokKind kind = keyword_kind(word, i - start);
            Token t = {0};
            t.kind = kind;
            t.line = line;
            t.text = word;
            t.text_len = i - start;
            tokvec_push(&toks, t);
            continue;
        }

        if (cp == '"') {
            int start_line = line;
            i = next;
            char *storage = arena_alloc(arena, len - i + 1);
            size_t used = 0;
            bool closed = false;
            while (i < len) {
                unsigned char cc = s[i];
                if (cc == '"') {
                    i++;
                    closed = true;
                    break;
                }
                if (cc == '\\') {
                    i++;
                    if (i >= len) break;
                    switch (s[i]) {
                        case 'n': storage[used++] = '\n'; break;
                        case 't': storage[used++] = '\t'; break;
                        case 'r': storage[used++] = '\r'; break;
                        case '0': storage[used++] = '\0'; break;
                        case '\\': storage[used++] = '\\'; break;
                        case '"': storage[used++] = '"'; break;
                        default: {
                            uint32_t bad = 0;
                            size_t at = i;
                            (void)utf8_decode(s, len, &at, &bad);
                            Buf shown;
                            buf_init(&shown);
                            if (bad) buf_put_cp(&shown, bad);
                            else buf_putc(&shown, (char)s[i]);
                            err_set(err, line, "unknown string escape `\\%s`",
                                    shown.data ? shown.data : "");
                            buf_free(&shown);
                            free(toks.items);
                            return false;
                        }
                    }
                    i++;
                } else if (cc == '\n') {
                    err_set(err, start_line, "unterminated string literal");
                    free(toks.items);
                    return false;
                } else {
                    storage[used++] = (char)cc;
                    i++;
                }
            }
            if (!closed) {
                err_set(err, start_line, "unterminated string literal");
                free(toks.items);
                return false;
            }
            Token t = {0};
            t.kind = TK_STR;
            t.line = start_line;
            t.text = storage;
            t.text_len = used;
            tokvec_push(&toks, t);
            continue;
        }

        size_t width = next - i;
        TokKind kind;
        bool known = true;
        if (cp == '-' && i + 1 < len && s[i + 1] == '>') {
            kind = TK_ARROW;
            width = 2;
        } else if (cp == ':' && i + 1 < len && s[i + 1] == ':') {
            kind = TK_CONS;
            width = 2;
        } else if (cp == '*' && i + 1 < len && s[i + 1] == '*') {
            kind = TK_POW;
            width = 2;
        } else if (cp == '<' && i + 1 < len && s[i + 1] == '=') {
            kind = TK_LE;
            width = 2;
        } else if (cp == '<' && i + 1 < len && s[i + 1] == '>') {
            kind = TK_NE;
            width = 2;
        } else if (cp == '>' && i + 1 < len && s[i + 1] == '=') {
            kind = TK_GE;
            width = 2;
        } else if (cp == '&' && i + 1 < len && s[i + 1] == '&') {
            kind = TK_AND;
            width = 2;
        } else if (cp == '|' && i + 1 < len && s[i + 1] == '|') {
            kind = TK_OR;
            width = 2;
        } else if (cp == '+') {
            kind = TK_PLUS;
        } else if (cp == '-') {
            kind = TK_MINUS;
        } else if (cp == '*') {
            kind = TK_STAR;
        } else if (cp == '/') {
            kind = TK_SLASH;
        } else if (cp == '%') {
            kind = TK_PERCENT;
        } else if (cp == '^') {
            kind = TK_CARET;
        } else if (cp == '=') {
            kind = TK_EQ;
        } else if (cp == '<') {
            kind = TK_LT;
        } else if (cp == '>') {
            kind = TK_GT;
        } else if (cp == '|') {
            kind = TK_PIPE;
        } else if (cp == '(') {
            kind = TK_LPAREN;
        } else if (cp == ')') {
            kind = TK_RPAREN;
        } else if (cp == '[') {
            kind = TK_LBRACKET;
        } else if (cp == ']') {
            kind = TK_RBRACKET;
        } else if (cp == ',') {
            kind = TK_COMMA;
        } else {
            known = false;
            kind = TK_EOF;
        }
        if (!known) {
            Buf shown;
            buf_init(&shown);
            buf_put_cp(&shown, cp);
            err_set(err, line, "unexpected character `%s`", shown.data ? shown.data : "");
            buf_free(&shown);
            free(toks.items);
            return false;
        }
        Token t = {0};
        t.kind = kind;
        t.line = line;
        tokvec_push(&toks, t);
        i += width;
    }

    Token eof = {0};
    eof.kind = TK_EOF;
    eof.line = line;
    tokvec_push(&toks, eof);
    *out_tokens = toks.items;
    *out_count = toks.len;
    return true;
}

/* ------------------------------------------------------------------------- */
/* AST                                                                       */
/* ------------------------------------------------------------------------- */

typedef enum {
    BIN_ADD,
    BIN_SUB,
    BIN_MUL,
    BIN_DIV,
    BIN_REM,
    BIN_POW,
    BIN_CONCAT,
    BIN_EQ,
    BIN_NE,
    BIN_LT,
    BIN_LE,
    BIN_GT,
    BIN_GE,
    BIN_CONS,
    BIN_AND,
    BIN_OR
} BinOp;

typedef enum { UN_NEG, UN_NOT } UnOp;

typedef enum {
    EX_INT,
    EX_FLOAT,
    EX_STR,
    EX_BOOL,
    EX_UNIT,
    EX_VAR,
    EX_LIST,
    EX_TUPLE,
    EX_IF,
    EX_MATCH,
    EX_FUN,
    EX_LET,
    EX_APPLY,
    EX_UNARY,
    EX_BINARY
} ExprKind;

typedef struct Expr Expr;
typedef struct Pattern Pattern;
typedef struct Env Env;

typedef struct {
    Pattern *pattern;
    Expr *guard;
    Expr *body;
    int line;
} Branch;

struct Pattern {
    enum {
        PAT_WILD,
        PAT_VAR,
        PAT_INT,
        PAT_FLOAT,
        PAT_STR,
        PAT_BOOL,
        PAT_UNIT,
        PAT_TUPLE,
        PAT_LIST,
        PAT_CONS
    } kind;
    const char *name;
    size_t name_len;
    long long integer;
    double number;
    const char *text;
    size_t text_len;
    int boolean;
    Pattern **items;
    size_t count;
    Pattern *head;
    Pattern *tail;
};

struct Expr {
    ExprKind kind;
    int line;
    union {
        long long integer;
        double number;
        struct {
            const char *text;
            size_t len;
        } string;
        int boolean;
        const char *var;
        struct {
            Expr **items;
            size_t count;
        } sequence;
        struct {
            Expr *cond;
            Expr *then_expr;
            Expr *else_expr;
        } if_expr;
        struct {
            Expr *scrutinee;
            Branch *branches;
            size_t count;
        } match_expr;
        struct {
            char **params;
            size_t count;
            Expr *body;
        } fun;
        struct {
            const char *name;
            char **params;
            size_t param_count;
            Expr *value;
            Expr *body;
            int rec;
        } let;
        struct {
            Expr *function;
            Expr *argument;
        } apply;
        struct {
            UnOp op;
            Expr *inner;
        } unary;
        struct {
            BinOp op;
            Expr *left;
            Expr *right;
        } binary;
    } as;
};

typedef struct {
    int is_let;
    int scene;
    int line;
    const char *name;
    char **params;
    size_t param_count;
    Expr *body;
    int rec;
} Item;

typedef struct {
    Item *items;
    size_t count;
} Program;

/* ------------------------------------------------------------------------- */
/* Parser                                                                    */
/* ------------------------------------------------------------------------- */

typedef struct {
    Arena *arena;
    Token *tokens;
    size_t count;
    size_t pos;
    int nl_guard;
    EmberError *err;
} Parser;

static Token *p_peek(Parser *p) { return &p->tokens[p->pos]; }
static TokKind p_kind(Parser *p) { return p->tokens[p->pos].kind; }
static int p_line(Parser *p) { return p->tokens[p->pos].line; }
static int p_prev_line(Parser *p) {
    return p->pos == 0 ? 0 : p->tokens[p->pos - 1].line;
}

static Token *p_advance(Parser *p) {
    Token *t = &p->tokens[p->pos];
    if (p->pos + 1 < p->count) p->pos++;
    return t;
}

static bool p_check(Parser *p, TokKind kind) { return p_kind(p) == kind; }

static bool p_eat(Parser *p, TokKind kind) {
    if (p_check(p, kind)) {
        p_advance(p);
        return true;
    }
    return false;
}

static void parser_expected(Parser *p, const char *what) {
    Buf found;
    buf_init(&found);
    token_desc(p_peek(p), &found);
    err_set(p->err, p_line(p), "expected %s, found %s", what,
            found.data ? found.data : "end of input");
    buf_free(&found);
}

static bool p_expect(Parser *p, TokKind kind, const char *what) {
    if (p_check(p, kind)) {
        p_advance(p);
        return true;
    }
    parser_expected(p, what);
    return false;
}

static const char *p_expect_ident(Parser *p, const char *what) {
    if (p_kind(p) == TK_IDENT) {
        Token *t = p_advance(p);
        return t->text;
    }
    parser_expected(p, what);
    return NULL;
}

static Expr *new_expr(Parser *p, ExprKind kind, int line) {
    Expr *e = arena_calloc(p->arena, sizeof(Expr));
    e->kind = kind;
    e->line = line;
    return e;
}

static Pattern *new_pattern(Parser *p, int kind) {
    Pattern *pat = arena_calloc(p->arena, sizeof(Pattern));
    pat->kind = kind;
    return pat;
}

static Expr *parse_expr(Parser *p, int min_prec);

static bool starts_atom(TokKind kind) {
    switch (kind) {
        case TK_INT:
        case TK_FLOAT:
        case TK_STR:
        case TK_IDENT:
        case TK_TRUE:
        case TK_FALSE:
        case TK_NIL:
        case TK_LPAREN:
        case TK_LBRACKET:
        case TK_IF:
        case TK_MATCH:
        case TK_FUN:
            return true;
        default:
            return false;
    }
}

static bool bin_op(TokKind kind, BinOp *op, int *prec, bool *right_assoc) {
    switch (kind) {
        case TK_OR: *op = BIN_OR; *prec = 1; *right_assoc = false; return true;
        case TK_AND: *op = BIN_AND; *prec = 2; *right_assoc = false; return true;
        case TK_EQ: *op = BIN_EQ; *prec = 3; *right_assoc = false; return true;
        case TK_NE: *op = BIN_NE; *prec = 3; *right_assoc = false; return true;
        case TK_LT: *op = BIN_LT; *prec = 3; *right_assoc = false; return true;
        case TK_LE: *op = BIN_LE; *prec = 3; *right_assoc = false; return true;
        case TK_GT: *op = BIN_GT; *prec = 3; *right_assoc = false; return true;
        case TK_GE: *op = BIN_GE; *prec = 3; *right_assoc = false; return true;
        case TK_CONS: *op = BIN_CONS; *prec = 4; *right_assoc = true; return true;
        case TK_PLUS: *op = BIN_ADD; *prec = 5; *right_assoc = false; return true;
        case TK_MINUS: *op = BIN_SUB; *prec = 5; *right_assoc = false; return true;
        case TK_CARET: *op = BIN_CONCAT; *prec = 5; *right_assoc = false; return true;
        case TK_STAR: *op = BIN_MUL; *prec = 6; *right_assoc = false; return true;
        case TK_SLASH: *op = BIN_DIV; *prec = 6; *right_assoc = false; return true;
        case TK_PERCENT: *op = BIN_REM; *prec = 6; *right_assoc = false; return true;
        case TK_POW: *op = BIN_POW; *prec = 7; *right_assoc = true; return true;
        default: return false;
    }
}

static Pattern *parse_pattern(Parser *p);
static Pattern *parse_pattern_cons(Parser *p);

static Pattern *parse_pattern_atom(Parser *p) {
    Token *tok = p_peek(p);
    switch (tok->kind) {
        case TK_IDENT: {
            p_advance(p);
            if (tok->text_len == 1 && tok->text[0] == '_') {
                return new_pattern(p, PAT_WILD);
            }
            Pattern *pat = new_pattern(p, PAT_VAR);
            pat->name = tok->text;
            pat->name_len = tok->text_len;
            return pat;
        }
        case TK_INT: {
            p_advance(p);
            Pattern *pat = new_pattern(p, PAT_INT);
            pat->integer = tok->integer;
            return pat;
        }
        case TK_FLOAT: {
            p_advance(p);
            Pattern *pat = new_pattern(p, PAT_FLOAT);
            pat->number = tok->number;
            return pat;
        }
        case TK_STR: {
            p_advance(p);
            Pattern *pat = new_pattern(p, PAT_STR);
            pat->text = tok->text;
            pat->text_len = tok->text_len;
            return pat;
        }
        case TK_TRUE:
        case TK_FALSE: {
            p_advance(p);
            Pattern *pat = new_pattern(p, PAT_BOOL);
            pat->boolean = tok->kind == TK_TRUE;
            return pat;
        }
        case TK_NIL: {
            p_advance(p);
            return new_pattern(p, PAT_LIST);
        }
        case TK_MINUS: {
            p_advance(p);
            Token *next = p_peek(p);
            if (next->kind == TK_INT) {
                p_advance(p);
                Pattern *pat = new_pattern(p, PAT_INT);
                pat->integer = -next->integer;
                return pat;
            }
            if (next->kind == TK_FLOAT) {
                p_advance(p);
                Pattern *pat = new_pattern(p, PAT_FLOAT);
                pat->number = -next->number;
                return pat;
            }
            parser_expected(p, "a number after `-` in a pattern");
            return NULL;
        }
        case TK_LPAREN: {
            p_advance(p);
            if (p_eat(p, TK_RPAREN)) return new_pattern(p, PAT_UNIT);
            Pattern *first = parse_pattern(p);
            if (!first) return NULL;
            if (p_eat(p, TK_COMMA)) {
                size_t cap = 4, count = 0;
                Pattern **items = arena_alloc(p->arena, cap * sizeof(Pattern *));
                items[count++] = first;
                for (;;) {
                    if (p_check(p, TK_RPAREN)) break;
                    Pattern *item = parse_pattern(p);
                    if (!item) return NULL;
                    if (count == cap) {
                        cap *= 2;
                        items = arena_grow(p->arena, items, count, cap,
                                           sizeof(Pattern *));
                    }
                    items[count++] = item;
                    if (!p_eat(p, TK_COMMA)) break;
                }
                if (!p_expect(p, TK_RPAREN, "`)` to close a tuple pattern")) {
                    return NULL;
                }
                Pattern *pat = new_pattern(p, PAT_TUPLE);
                pat->items = items;
                pat->count = count;
                return pat;
            }
            if (!p_expect(p, TK_RPAREN, "`)` to close a pattern group")) {
                return NULL;
            }
            return first;
        }
        case TK_LBRACKET: {
            p_advance(p);
            size_t cap = 4, count = 0;
            Pattern **items = arena_alloc(p->arena, cap * sizeof(Pattern *));
            if (p_eat(p, TK_RBRACKET)) {
                Pattern *pat = new_pattern(p, PAT_LIST);
                pat->items = items;
                pat->count = 0;
                return pat;
            }
            for (;;) {
                Pattern *item = parse_pattern(p);
                if (!item) return NULL;
                if (count == cap) {
                    cap *= 2;
                    items = arena_grow(p->arena, items, count, cap,
                                       sizeof(Pattern *));
                }
                items[count++] = item;
                if (p_eat(p, TK_COMMA)) {
                    if (p_check(p, TK_RBRACKET)) break;
                } else {
                    break;
                }
            }
            if (!p_expect(p, TK_RBRACKET, "`]` to close a list pattern")) {
                return NULL;
            }
            Pattern *pat = new_pattern(p, PAT_LIST);
            pat->items = items;
            pat->count = count;
            return pat;
        }
        default:
            parser_expected(p, "a pattern");
            return NULL;
    }
}

static Pattern *parse_pattern_cons(Parser *p) {
    Pattern *left = parse_pattern_atom(p);
    if (!left) return NULL;
    if (p_eat(p, TK_CONS)) {
        Pattern *right = parse_pattern_cons(p);
        if (!right) return NULL;
        Pattern *pat = new_pattern(p, PAT_CONS);
        pat->head = left;
        pat->tail = right;
        return pat;
    }
    return left;
}

static Pattern *parse_pattern(Parser *p) { return parse_pattern_cons(p); }

static Expr *parse_group(Parser *p) {
    int line = p_line(p);
    p_advance(p);
    int saved = p->nl_guard;
    p->nl_guard = 0;
    if (p_eat(p, TK_RPAREN)) {
        p->nl_guard = saved;
        return new_expr(p, EX_UNIT, line);
    }
    Expr *first = parse_expr(p, 0);
    if (!first) {
        p->nl_guard = saved;
        return NULL;
    }
    if (p_eat(p, TK_COMMA)) {
        size_t cap = 4, count = 0;
        Expr **items = arena_alloc(p->arena, cap * sizeof(Expr *));
        items[count++] = first;
        for (;;) {
            if (p_check(p, TK_RPAREN)) break;
            Expr *item = parse_expr(p, 0);
            if (!item) {
                p->nl_guard = saved;
                return NULL;
            }
            if (count == cap) {
                cap *= 2;
                items = arena_grow(p->arena, items, count, cap, sizeof(Expr *));
            }
            items[count++] = item;
            if (!p_eat(p, TK_COMMA)) break;
        }
        if (!p_expect(p, TK_RPAREN, "`)` to close a tuple")) {
            p->nl_guard = saved;
            return NULL;
        }
        p->nl_guard = saved;
        Expr *e = new_expr(p, EX_TUPLE, line);
        e->as.sequence.items = items;
        e->as.sequence.count = count;
        return e;
    }
    if (!p_expect(p, TK_RPAREN, "`)` to close a group")) {
        p->nl_guard = saved;
        return NULL;
    }
    p->nl_guard = saved;
    return first;
}

static Expr *parse_list_literal(Parser *p) {
    int line = p_line(p);
    p_advance(p);
    int saved = p->nl_guard;
    p->nl_guard = 0;
    size_t cap = 4, count = 0;
    Expr **items = arena_alloc(p->arena, cap * sizeof(Expr *));
    if (p_eat(p, TK_RBRACKET)) {
        p->nl_guard = saved;
        Expr *e = new_expr(p, EX_LIST, line);
        e->as.sequence.items = items;
        e->as.sequence.count = 0;
        return e;
    }
    for (;;) {
        Expr *item = parse_expr(p, 0);
        if (!item) {
            p->nl_guard = saved;
            return NULL;
        }
        if (count == cap) {
            cap *= 2;
            items = arena_grow(p->arena, items, count, cap, sizeof(Expr *));
        }
        items[count++] = item;
        if (p_eat(p, TK_COMMA)) {
            if (p_check(p, TK_RBRACKET)) break;
        } else {
            break;
        }
    }
    if (!p_expect(p, TK_RBRACKET, "`]` to close a list")) {
        p->nl_guard = saved;
        return NULL;
    }
    p->nl_guard = saved;
    Expr *e = new_expr(p, EX_LIST, line);
    e->as.sequence.items = items;
    e->as.sequence.count = count;
    return e;
}

static Expr *parse_if(Parser *p) {
    int line = p_line(p);
    p_advance(p);
    Expr *cond = parse_expr(p, 0);
    if (!cond) return NULL;
    if (!p_expect(p, TK_THEN, "`ならば`")) return NULL;
    Expr *then_expr = parse_expr(p, 0);
    if (!then_expr) return NULL;
    if (!p_expect(p, TK_ELSE, "`そうでなければ`")) return NULL;
    Expr *else_expr = parse_expr(p, 0);
    if (!else_expr) return NULL;
    Expr *e = new_expr(p, EX_IF, line);
    e->as.if_expr.cond = cond;
    e->as.if_expr.then_expr = then_expr;
    e->as.if_expr.else_expr = else_expr;
    return e;
}

static Expr *parse_match(Parser *p) {
    int line = p_line(p);
    p_advance(p);
    Expr *scrutinee = parse_expr(p, 0);
    if (!scrutinee) return NULL;
    if (!p_expect(p, TK_WITH, "`対象` after the match subject")) return NULL;

    size_t cap = 4, count = 0;
    Branch *branches = arena_alloc(p->arena, cap * sizeof(Branch));
    while (p_eat(p, TK_PIPE)) {
        int bline = p_prev_line(p);
        Pattern *pat = parse_pattern(p);
        if (!pat) return NULL;
        Expr *guard = NULL;
        if (p_eat(p, TK_WHEN)) {
            guard = parse_expr(p, 0);
            if (!guard) return NULL;
        }
        if (!p_expect(p, TK_ARROW, "`->` after a match pattern")) return NULL;
        Expr *body = parse_expr(p, 0);
        if (!body) return NULL;
        if (count == cap) {
            cap *= 2;
            branches = arena_grow(p->arena, branches, count, cap,
                                  sizeof(Branch));
        }
        branches[count].pattern = pat;
        branches[count].guard = guard;
        branches[count].body = body;
        branches[count].line = bline;
        count++;
    }
    if (count == 0) {
        err_set(p->err, line,
                "match needs at least one `| pattern -> expression` branch");
        return NULL;
    }
    Expr *e = new_expr(p, EX_MATCH, line);
    e->as.match_expr.scrutinee = scrutinee;
    e->as.match_expr.branches = branches;
    e->as.match_expr.count = count;
    return e;
}

static Expr *parse_fun(Parser *p) {
    int line = p_line(p);
    p_advance(p);
    size_t cap = 4, count = 0;
    char **params = arena_alloc(p->arena, cap * sizeof(char *));
    while (p_kind(p) == TK_IDENT) {
        Token *t = p_advance(p);
        if (count == cap) {
            cap *= 2;
            params = arena_grow(p->arena, params, count, cap, sizeof(char *));
        }
        params[count++] = (char *)t->text;
    }
    if (!p_expect(p, TK_ARROW, "`->` after `関数` parameters")) return NULL;
    Expr *body = parse_expr(p, 0);
    if (!body) return NULL;
    Expr *e = new_expr(p, EX_FUN, line);
    e->as.fun.params = params;
    e->as.fun.count = count;
    e->as.fun.body = body;
    return e;
}

static Expr *parse_let_expr(Parser *p) {
    int line = p_line(p);
    p_advance(p); /* 束縛 */
    int rec = p_eat(p, TK_REC);
    const char *name = p_expect_ident(p, "a binding name after `束縛`");
    if (!name) return NULL;
    size_t cap = 4, count = 0;
    char **params = arena_alloc(p->arena, cap * sizeof(char *));
    while (p_kind(p) == TK_IDENT) {
        Token *t = p_advance(p);
        if (count == cap) {
            cap *= 2;
            params = arena_grow(p->arena, params, count, cap, sizeof(char *));
        }
        params[count++] = (char *)t->text;
    }
    if (!p_expect(p, TK_EQ, "`=` after a binding name")) return NULL;
    Expr *value = parse_expr(p, 0);
    if (!value) return NULL;
    if (!p_expect(p, TK_IN, "`にて` to close a nested `束縛`")) return NULL;
    Expr *body = parse_expr(p, 0);
    if (!body) return NULL;
    Expr *e = new_expr(p, EX_LET, line);
    e->as.let.name = name;
    e->as.let.params = params;
    e->as.let.param_count = count;
    e->as.let.value = value;
    e->as.let.body = body;
    e->as.let.rec = rec;
    return e;
}

static Expr *parse_atom(Parser *p) {
    Token *tok = p_peek(p);
    switch (tok->kind) {
        case TK_INT: {
            p_advance(p);
            Expr *e = new_expr(p, EX_INT, tok->line);
            e->as.integer = tok->integer;
            return e;
        }
        case TK_FLOAT: {
            p_advance(p);
            Expr *e = new_expr(p, EX_FLOAT, tok->line);
            e->as.number = tok->number;
            return e;
        }
        case TK_STR: {
            p_advance(p);
            Expr *e = new_expr(p, EX_STR, tok->line);
            e->as.string.text = tok->text;
            e->as.string.len = tok->text_len;
            return e;
        }
        case TK_TRUE:
        case TK_FALSE: {
            p_advance(p);
            Expr *e = new_expr(p, EX_BOOL, tok->line);
            e->as.boolean = tok->kind == TK_TRUE;
            return e;
        }
        case TK_NIL: {
            p_advance(p);
            Expr *e = new_expr(p, EX_LIST, tok->line);
            e->as.sequence.items = NULL;
            e->as.sequence.count = 0;
            return e;
        }
        case TK_IDENT: {
            p_advance(p);
            Expr *e = new_expr(p, EX_VAR, tok->line);
            e->as.var = tok->text;
            return e;
        }
        case TK_LPAREN: return parse_group(p);
        case TK_LBRACKET: return parse_list_literal(p);
        case TK_IF: return parse_if(p);
        case TK_MATCH: return parse_match(p);
        case TK_FUN: return parse_fun(p);
        default:
            parser_expected(p, "an expression");
            return NULL;
    }
}

static Expr *parse_unary(Parser *p) {
    if (p_eat(p, TK_MINUS)) {
        int line = p_prev_line(p);
        Expr *inner = parse_unary(p);
        if (!inner) return NULL;
        Expr *e = new_expr(p, EX_UNARY, line);
        e->as.unary.op = UN_NEG;
        e->as.unary.inner = inner;
        return e;
    }
    if (p_eat(p, TK_NOT)) {
        int line = p_prev_line(p);
        Expr *inner = parse_unary(p);
        if (!inner) return NULL;
        Expr *e = new_expr(p, EX_UNARY, line);
        e->as.unary.op = UN_NOT;
        e->as.unary.inner = inner;
        return e;
    }
    return parse_atom(p);
}

static Expr *parse_expr(Parser *p, int min_prec) {
    if (min_prec == 0 && p_check(p, TK_LET)) {
        return parse_let_expr(p);
    }
    Expr *lhs = parse_unary(p);
    if (!lhs) return NULL;

    for (;;) {
        TokKind kind = p_kind(p);
        BinOp op;
        int prec;
        bool right_assoc;
        if (bin_op(kind, &op, &prec, &right_assoc)) {
            if (prec < min_prec) break;
            int line = p_line(p);
            p_advance(p);
            int next_min = right_assoc ? prec : prec + 1;
            Expr *rhs = parse_expr(p, next_min);
            if (!rhs) return NULL;
            Expr *e = new_expr(p, EX_BINARY, line);
            e->as.binary.op = op;
            e->as.binary.left = lhs;
            e->as.binary.right = rhs;
            lhs = e;
            continue;
        }
        if (starts_atom(kind)) {
            if (p->nl_guard && p_line(p) > p_prev_line(p)) break;
            int line = p_line(p);
            Expr *arg = parse_atom(p);
            if (!arg) return NULL;
            Expr *e = new_expr(p, EX_APPLY, line);
            e->as.apply.function = lhs;
            e->as.apply.argument = arg;
            lhs = e;
            continue;
        }
        break;
    }
    return lhs;
}

static Item *parse_item(Parser *p) {
    Item *item = arena_calloc(p->arena, sizeof(Item));
    if (p_check(p, TK_LET) || p_check(p, TK_SCENE)) {
        item->scene = p_check(p, TK_SCENE);
        item->line = p_line(p);
        p_advance(p);
        item->rec = p_eat(p, TK_REC);
        item->name = p_expect_ident(p, "a binding name after `束縛`");
        if (!item->name) return NULL;
        size_t cap = 4, count = 0;
        char **params = arena_alloc(p->arena, cap * sizeof(char *));
        while (p_kind(p) == TK_IDENT) {
            Token *t = p_advance(p);
            if (count == cap) {
                cap *= 2;
                params = arena_grow(p->arena, params, count, cap,
                                    sizeof(char *));
            }
            params[count++] = (char *)t->text;
        }
        item->params = params;
        item->param_count = count;
        if (!p_expect(p, TK_EQ, "`=` after a binding name")) return NULL;

        int saved = p->nl_guard;
        p->nl_guard = 1;
        Expr *body = parse_expr(p, 0);
        p->nl_guard = saved;
        if (!body) return NULL;

        if (p_eat(p, TK_IN)) {
            p->nl_guard = 1;
            Expr *rest = parse_expr(p, 0);
            p->nl_guard = saved;
            if (!rest) return NULL;
            Expr *let = arena_calloc(p->arena, sizeof(Expr));
            let->kind = EX_LET;
            let->line = item->line;
            let->as.let.name = item->name;
            let->as.let.params = item->params;
            let->as.let.param_count = item->param_count;
            let->as.let.value = body;
            let->as.let.body = rest;
            let->as.let.rec = item->rec;
            item->is_let = 0;
            item->body = let;
            return item;
        }

        item->is_let = 1;
        item->body = body;
        return item;
    }

    p->nl_guard = 1;
    Expr *expr = parse_expr(p, 0);
    if (!expr) return NULL;
    item->is_let = 0;
    item->body = expr;
    item->line = expr->line;
    return item;
}

static bool parse_program(Parser *p, Program *program) {
    size_t cap = 8, count = 0;
    Item *items = arena_alloc(p->arena, cap * sizeof(Item));
    while (!p_check(p, TK_EOF)) {
        size_t before = p->pos;
        Item *item = parse_item(p);
        if (!item) {
            program->items = NULL;
            program->count = 0;
            return false;
        }
        if (p->pos == before) {
            parser_expected(p, "an expression");
            program->items = NULL;
            program->count = 0;
            return false;
        }
        if (count == cap) {
            cap *= 2;
            items = arena_grow(p->arena, items, count, cap, sizeof(Item));
        }
        items[count++] = *item;
    }
    program->items = items;
    program->count = count;
    return true;
}


/* ------------------------------------------------------------------------- */
/* Runtime values                                                            */
/* ------------------------------------------------------------------------- */

typedef enum {
    V_INT,
    V_FLOAT,
    V_STR,
    V_BOOL,
    V_UNIT,
    V_LIST,
    V_TUPLE,
    V_CLOSURE,
    V_BUILTIN
} ValueKind;

typedef struct Value Value;

typedef struct {
    Value **items;
    size_t count;
} ValueVec;

typedef struct {
    const char *name;
    size_t name_len;
    Value *value;
} Var;

struct Env {
    Env *parent;
    Var *vars;
    size_t count;
    size_t cap;
};

struct Value {
    ValueKind kind;
    union {
        long long integer;
        double number;
        struct {
            char *data;
            size_t len;
        } string;
        int boolean;
        ValueVec sequence;
        struct {
            char **params;
            size_t param_count;
            Expr *body;
            Env *env;
            ValueVec applied;
        } closure;
        struct {
            const char *name;
            ValueVec args;
        } builtin;
    } as;
};

static Value *value_new(Arena *a, ValueKind kind) {
    Value *v = arena_calloc(a, sizeof(Value));
    v->kind = kind;
    return v;
}

static Value *value_int(Arena *a, long long n) {
    Value *v = value_new(a, V_INT);
    v->as.integer = n;
    return v;
}

static Value *value_float(Arena *a, double f) {
    Value *v = value_new(a, V_FLOAT);
    v->as.number = f;
    return v;
}

static Value *value_bool(Arena *a, int b) {
    Value *v = value_new(a, V_BOOL);
    v->as.boolean = b != 0;
    return v;
}

static Value *value_unit(Arena *a) { return value_new(a, V_UNIT); }

static Value *value_string_n(Arena *a, const char *s, size_t n) {
    Value *v = value_new(a, V_STR);
    char *copy = arena_alloc(a, n + 1);
    if (n) memcpy(copy, s, n);
    copy[n] = '\0';
    v->as.string.data = copy;
    v->as.string.len = n;
    return v;
}

static Value *value_list(Arena *a, Value **items, size_t count) {
    Value *v = value_new(a, V_LIST);
    Value **copy = arena_alloc(a, (count ? count : 1) * sizeof(Value *));
    if (count) memcpy(copy, items, count * sizeof(Value *));
    v->as.sequence.items = copy;
    v->as.sequence.count = count;
    return v;
}

static Value *value_tuple(Arena *a, Value **items, size_t count) {
    Value *v = value_new(a, V_TUPLE);
    Value **copy = arena_alloc(a, (count ? count : 1) * sizeof(Value *));
    if (count) memcpy(copy, items, count * sizeof(Value *));
    v->as.sequence.items = copy;
    v->as.sequence.count = count;
    return v;
}

static Value *value_builtin(Arena *a, const char *name, Value **args,
                            size_t nargs) {
    Value *v = value_new(a, V_BUILTIN);
    v->as.builtin.name = name;
    Value **copy = arena_alloc(a, (nargs ? nargs : 1) * sizeof(Value *));
    if (nargs) memcpy(copy, args, nargs * sizeof(Value *));
    v->as.builtin.args.items = copy;
    v->as.builtin.args.count = nargs;
    return v;
}

static Env *env_new(Arena *a, Env *parent) {
    Env *env = arena_calloc(a, sizeof(Env));
    env->parent = parent;
    return env;
}

static void env_bind(Arena *a, Env *env, const char *name, Value *value) {
    for (size_t i = 0; i < env->count; i++) {
        if (strcmp(env->vars[i].name, name) == 0) {
            env->vars[i].value = value;
            return;
        }
    }
    if (env->count == env->cap) {
        env->cap = env->cap ? env->cap * 2 : 8;
        env->vars = arena_grow(a, env->vars, env->count, env->cap,
                               sizeof(Var));
    }
    env->vars[env->count].name = name;
    env->vars[env->count].name_len = strlen(name);
    env->vars[env->count].value = value;
    env->count++;
}

static Value *env_lookup(Env *env, const char *name) {
    for (Env *cursor = env; cursor; cursor = cursor->parent) {
        for (size_t i = cursor->count; i > 0; i--) {
            Var *var = &cursor->vars[i - 1];
            if (strcmp(var->name, name) == 0) return var->value;
        }
    }
    return NULL;
}

static const char *type_name(const Value *v) {
    switch (v->kind) {
        case V_INT: return "int";
        case V_FLOAT: return "float";
        case V_STR: return "string";
        case V_BOOL: return "bool";
        case V_UNIT: return "unit";
        case V_LIST: return "list";
        case V_TUPLE: return "tuple";
        case V_CLOSURE: return "function";
        case V_BUILTIN: return "builtin";
    }
    return "value";
}

/* ------------------------------------------------------------------------- */
/* Display                                                                   */
/* ------------------------------------------------------------------------- */

static void float_to_buf(Buf *out, double f) {
    if (isnan(f)) {
        buf_puts(out, "nan");
        return;
    }
    if (isinf(f)) {
        buf_puts(out, f > 0.0 ? "inf" : "-inf");
        return;
    }
    if (f == trunc(f) && fabs(f) < 1e16) {
        buf_printf(out, "%.1f", f);
        return;
    }

    char tmp[128];
    int chosen = 17;
    for (int p = 1; p <= 17; p++) {
        (void)snprintf(tmp, sizeof(tmp), "%.*g", p, f);
        char *end = NULL;
        double round = strtod(tmp, &end);
        if (end && *end == '\0' && round == f) {
            chosen = p;
            break;
        }
    }
    (void)snprintf(tmp, sizeof(tmp), "%.*g", chosen, f);

    const char *e = strchr(tmp, 'e');
    if (!e) e = strchr(tmp, 'E');
    if (!e) {
        buf_puts(out, tmp);
        return;
    }

    char mantissa[128];
    size_t mlen = (size_t)(e - tmp);
    if (mlen >= sizeof(mantissa)) mlen = sizeof(mantissa) - 1;
    memcpy(mantissa, tmp, mlen);
    mantissa[mlen] = '\0';
    int exponent = atoi(e + 1);

    const char *m = mantissa;
    if (*m == '-') {
        buf_putc(out, '-');
        m++;
    }
    const char *dot = strchr(m, '.');
    size_t digits_before = dot ? (size_t)(dot - m) : strlen(m);
    char digits[128];
    size_t nd = 0;
    for (const char *q = m; *q; q++) {
        if (*q >= '0' && *q <= '9') {
            if (nd + 1 < sizeof(digits)) digits[nd++] = *q;
        }
    }
    digits[nd] = '\0';
    if (nd == 0) {
        buf_puts(out, "0");
        return;
    }

    long point = (long)digits_before + (long)exponent;
    if (point <= 0) {
        buf_puts(out, "0.");
        for (long i = 0; i < -point; i++) buf_putc(out, '0');
        buf_puts(out, digits);
    } else if ((size_t)point >= nd) {
        buf_puts(out, digits);
        for (size_t i = nd; i < (size_t)point; i++) buf_putc(out, '0');
    } else {
        buf_put(out, digits, (size_t)point);
        buf_putc(out, '.');
        buf_puts(out, digits + point);
    }
}

static void quote_string(Buf *out, const char *s, size_t len) {
    buf_putc(out, '"');
    for (size_t i = 0; i < len; i++) {
        switch (s[i]) {
            case '\\': buf_puts(out, "\\\\"); break;
            case '"': buf_puts(out, "\\\""); break;
            case '\n': buf_puts(out, "\\n"); break;
            case '\t': buf_puts(out, "\\t"); break;
            case '\r': buf_puts(out, "\\r"); break;
            default: buf_putc(out, s[i]); break;
        }
    }
    buf_putc(out, '"');
}

static void display_value(Buf *out, const Value *v, int top) {
    switch (v->kind) {
        case V_INT:
            buf_printf(out, "%lld", v->as.integer);
            break;
        case V_FLOAT:
            float_to_buf(out, v->as.number);
            break;
        case V_STR:
            if (top) buf_put(out, v->as.string.data, v->as.string.len);
            else quote_string(out, v->as.string.data, v->as.string.len);
            break;
        case V_BOOL:
            buf_puts(out, v->as.boolean ? "真" : "偽");
            break;
        case V_UNIT:
            buf_puts(out, "()");
            break;
        case V_LIST:
        case V_TUPLE: {
            int is_list = v->kind == V_LIST;
            buf_putc(out, is_list ? '[' : '(');
            for (size_t i = 0; i < v->as.sequence.count; i++) {
                if (i) buf_puts(out, ", ");
                display_value(out, v->as.sequence.items[i], 0);
            }
            buf_putc(out, is_list ? ']' : ')');
            break;
        }
        case V_CLOSURE:
            buf_puts(out, "<function>");
            break;
        case V_BUILTIN:
            buf_puts(out, "<builtin ");
            buf_puts(out, v->as.builtin.name);
            buf_putc(out, '>');
            break;
    }
}

/* ------------------------------------------------------------------------- */
/* Evaluator                                                                 */
/* ------------------------------------------------------------------------- */

typedef struct {
    Arena *arena;
    Buf *out;
    int call_depth;
} EvalCtx;

static bool truthy(const Value *v) {
    return !(v->kind == V_BOOL && !v->as.boolean);
}

static const char *const BUILTIN_NAMES[] = {
    "表示", "文字列", "整数", "小数", "長さ", "先頭", "残り", "範囲", "写像",
    "選別", "畳込", "絶対値", "床", "平方根", "最大", "最小", "逆順", "連結",
    "丸", "日付", "保存", "読込",
    "頁", "題", "副", "文", "小", "縦", "横", "枠", "指標", "表", "棒", "折",
    "環", "進", "釦", "区", "標", "貼",
};
static const size_t BUILTIN_COUNT =
    sizeof(BUILTIN_NAMES) / sizeof(BUILTIN_NAMES[0]);

static size_t builtin_arity(const char *name) {
    if (strcmp(name, "表示") == 0 || strcmp(name, "文字列") == 0 ||
        strcmp(name, "整数") == 0 || strcmp(name, "小数") == 0 ||
        strcmp(name, "長さ") == 0 || strcmp(name, "先頭") == 0 ||
        strcmp(name, "残り") == 0 || strcmp(name, "絶対値") == 0 ||
        strcmp(name, "床") == 0 || strcmp(name, "平方根") == 0 ||
        strcmp(name, "逆順") == 0 || strcmp(name, "丸") == 0 ||
        strcmp(name, "読込") == 0 || strcmp(name, "日付") == 0 || strcmp(name, "題") == 0 ||
        strcmp(name, "副") == 0 || strcmp(name, "縦") == 0 ||
        strcmp(name, "横") == 0 || strcmp(name, "区") == 0) {
        return 1;
    }
    if (strcmp(name, "範囲") == 0 || strcmp(name, "写像") == 0 ||
        strcmp(name, "選別") == 0 || strcmp(name, "最大") == 0 ||
        strcmp(name, "最小") == 0 || strcmp(name, "連結") == 0 ||
        strcmp(name, "保存") == 0 || strcmp(name, "文") == 0 ||
        strcmp(name, "小") == 0 || strcmp(name, "枠") == 0 ||
        strcmp(name, "表") == 0 || strcmp(name, "棒") == 0 ||
        strcmp(name, "折") == 0 || strcmp(name, "標") == 0 ||
        strcmp(name, "貼") == 0) {
        return 2;
    }
    if (strcmp(name, "畳込") == 0 || strcmp(name, "頁") == 0 ||
        strcmp(name, "進") == 0 || strcmp(name, "環") == 0 ||
        strcmp(name, "釦") == 0) {
        return 3;
    }
    if (strcmp(name, "指標") == 0) return 5;
    return 0;
}

static Env *root_env(Arena *a) {
    Env *env = env_new(a, NULL);
    for (size_t i = 0; i < BUILTIN_COUNT; i++) {
        Value *b = value_builtin(a, BUILTIN_NAMES[i], NULL, 0);
        env_bind(a, env, BUILTIN_NAMES[i], b);
    }
    return env;
}

static Value *eval_expr(Expr *expr, Env *env, EvalCtx *ctx, EmberError *err);
static Value *apply_value(Value *f, Value *arg, int line, EvalCtx *ctx,
                          EmberError *err);
static Value *call_builtin(const char *name, Value **args, size_t nargs,
                           int line, EvalCtx *ctx, EmberError *err);

static bool as_num(const Value *v, bool *is_float, long long *i, double *f) {
    if (v->kind == V_INT) {
        *is_float = false;
        *i = v->as.integer;
        *f = (double)v->as.integer;
        return true;
    }
    if (v->kind == V_FLOAT) {
        *is_float = true;
        *i = 0;
        *f = v->as.number;
        return true;
    }
    return false;
}

static bool checked_add_i64(long long a, long long b, long long *out) {
    return !__builtin_add_overflow(a, b, out);
}
static bool checked_sub_i64(long long a, long long b, long long *out) {
    return !__builtin_sub_overflow(a, b, out);
}
static bool checked_mul_i64(long long a, long long b, long long *out) {
    return !__builtin_mul_overflow(a, b, out);
}

static bool checked_pow_i64(long long base, unsigned long long exp,
                            long long *out) {
    long long result = 1;
    long long factor = base;
    while (exp > 0) {
        if (exp & 1ULL) {
            if (!checked_mul_i64(result, factor, &result)) return false;
        }
        exp >>= 1;
        if (exp) {
            if (!checked_mul_i64(factor, factor, &factor)) return false;
        }
    }
    *out = result;
    return true;
}

/* Compare a 64-bit integer with a double exactly, without rounding the
 * integer through a double.  Returns <0/0/>0; *ok is false for NaN. */
static int compare_int_double(long long i, double f, bool *ok) {
    *ok = true;
    if (isnan(f)) {
        *ok = false;
        return 0;
    }
    if (f >= 9223372036854775808.0) return -1;
    if (f < -9223372036854775808.0) return 1;
    long long truncated = (long long)f;
    if (i < truncated) return -1;
    if (i > truncated) return 1;
    double fraction = f - (double)truncated;
    if (fraction > 0.0) return -1;
    if (fraction < 0.0) return 1;
    return 0;
}

static int values_equal(const Value *a, const Value *b, int line,
                        EmberError *err) {
    if ((a->kind == V_CLOSURE || a->kind == V_BUILTIN) ||
        (b->kind == V_CLOSURE || b->kind == V_BUILTIN)) {
        err_set(err, line, "cannot compare functions with `=` or `<>`");
        return -1;
    }
    if (a->kind == V_INT && b->kind == V_INT)
        return a->as.integer == b->as.integer;
    if (a->kind == V_FLOAT && b->kind == V_FLOAT)
        return a->as.number == b->as.number;
    if (a->kind == V_INT && b->kind == V_FLOAT) {
        bool ok = false;
        return compare_int_double(a->as.integer, b->as.number, &ok) == 0 && ok;
    }
    if (a->kind == V_FLOAT && b->kind == V_INT) {
        bool ok = false;
        return compare_int_double(b->as.integer, a->as.number, &ok) == 0 && ok;
    }
    if (a->kind == V_STR && b->kind == V_STR)
        return a->as.string.len == b->as.string.len &&
               memcmp(a->as.string.data, b->as.string.data,
                      a->as.string.len) == 0;
    if (a->kind == V_BOOL && b->kind == V_BOOL)
        return a->as.boolean == b->as.boolean;
    if (a->kind == V_UNIT && b->kind == V_UNIT) return 1;
    if ((a->kind == V_LIST && b->kind == V_LIST) ||
        (a->kind == V_TUPLE && b->kind == V_TUPLE)) {
        if (a->as.sequence.count != b->as.sequence.count) return 0;
        for (size_t i = 0; i < a->as.sequence.count; i++) {
            int same = values_equal(a->as.sequence.items[i],
                                    b->as.sequence.items[i], line, err);
            if (same <= 0) return same;
        }
        return 1;
    }
    return 0;
}

static int compare_values(const Value *a, const Value *b, int line,
                          EmberError *err, bool *ok) {
    *ok = true;
    if (a->kind == V_STR && b->kind == V_STR) {
        size_t n = a->as.string.len < b->as.string.len ? a->as.string.len
                                                       : b->as.string.len;
        int cmp = n ? memcmp(a->as.string.data, b->as.string.data, n) : 0;
        if (cmp < 0) return -1;
        if (cmp > 0) return 1;
        if (a->as.string.len < b->as.string.len) return -1;
        if (a->as.string.len > b->as.string.len) return 1;
        return 0;
    }
    if (a->kind == V_INT && b->kind == V_INT) {
        if (a->as.integer < b->as.integer) return -1;
        if (a->as.integer > b->as.integer) return 1;
        return 0;
    }
    if (a->kind == V_INT && b->kind == V_FLOAT) {
        int cmp = compare_int_double(a->as.integer, b->as.number, ok);
        if (!*ok) {
            err_set(err, line, "cannot compare NaN values");
            return 0;
        }
        return cmp;
    }
    if (a->kind == V_FLOAT && b->kind == V_INT) {
        int cmp = -compare_int_double(b->as.integer, a->as.number, ok);
        if (!*ok) {
            err_set(err, line, "cannot compare NaN values");
            return 0;
        }
        return cmp;
    }
    if (a->kind == V_FLOAT && b->kind == V_FLOAT) {
        if (isnan(a->as.number) || isnan(b->as.number)) {
            err_set(err, line, "cannot compare NaN values");
            *ok = false;
            return 0;
        }
        if (a->as.number < b->as.number) return -1;
        if (a->as.number > b->as.number) return 1;
        return 0;
    }
    err_set(err, line, "cannot compare %s with %s", type_name(a),
            type_name(b));
    *ok = false;
    return 0;
}

static Value *expect_int(Value *v, int line, const char *who, EmberError *err) {
    if (v->kind == V_INT) return v;
    err_set(err, line, "`%s` expects an int, got %s", who, type_name(v));
    return NULL;
}

static Value *expect_list(Value *v, int line, const char *who,
                          EmberError *err) {
    if (v->kind == V_LIST) return v;
    err_set(err, line, "`%s` expects a list, got %s", who, type_name(v));
    return NULL;
}

/* The helpers above need an arena; these wrappers are defined after the arena
 * threaded through every runtime constructor. */

static Value *binop_value(Arena *arena, BinOp op, Value *a, Value *b, int line,
                          EvalCtx *ctx, EmberError *err) {
    (void)ctx;
    switch (op) {
        case BIN_ADD: {
            if (a->kind == V_INT && b->kind == V_INT) {
                long long r;
                if (!checked_add_i64(a->as.integer, b->as.integer, &r)) {
                    err_set(err, line, "integer overflow in `+`");
                    return NULL;
                }
                return value_int(arena, r);
            }
            if (a->kind == V_STR && b->kind == V_STR) {
                Buf merged;
                buf_init(&merged);
                buf_put(&merged, a->as.string.data, a->as.string.len);
                buf_put(&merged, b->as.string.data, b->as.string.len);
                Value *v = value_string_n(arena, merged.data, merged.len);
                buf_free(&merged);
                return v;
            }
            if (a->kind == V_LIST && b->kind == V_LIST) {
                size_t n = a->as.sequence.count + b->as.sequence.count;
                Value **items = arena_alloc(arena, (n ? n : 1) * sizeof(Value *));
                if (a->as.sequence.count) {
                    memcpy(items, a->as.sequence.items,
                           a->as.sequence.count * sizeof(Value *));
                }
                if (b->as.sequence.count) {
                    memcpy(items + a->as.sequence.count, b->as.sequence.items,
                           b->as.sequence.count * sizeof(Value *));
                }
                return value_list(arena, items, n);
            }
            bool af, bf;
            long long ai, bi;
            double ad, bd;
            if (as_num(a, &af, &ai, &ad) && as_num(b, &bf, &bi, &bd)) {
                return value_float(arena, ad + bd);
            }
            err_set(err, line, "cannot add %s and %s", type_name(a),
                    type_name(b));
            return NULL;
        }
        case BIN_SUB:
        case BIN_MUL: {
            bool af, bf;
            long long ai, bi;
            double ad, bd;
            if (!as_num(a, &af, &ai, &ad) || !as_num(b, &bf, &bi, &bd)) {
                if (op == BIN_SUB) {
                    err_set(err, line, "cannot use `-` on %s and %s",
                            type_name(a), type_name(b));
                } else {
                    err_set(err, line, "cannot multiply %s and %s",
                            type_name(a), type_name(b));
                }
                return NULL;
            }
            if (!af && !bf) {
                long long r;
                bool ok = op == BIN_SUB
                              ? checked_sub_i64(ai, bi, &r)
                              : checked_mul_i64(ai, bi, &r);
                if (!ok) {
                    err_set(err, line, "integer overflow in `%s`",
                            op == BIN_SUB ? "-" : "*");
                    return NULL;
                }
                return value_int(arena, r);
            }
            return value_float(arena, op == BIN_SUB ? ad - bd : ad * bd);
        }
        case BIN_DIV: {
            bool af, bf;
            long long ai, bi;
            double ad, bd;
            if (!as_num(a, &af, &ai, &ad) || !as_num(b, &bf, &bi, &bd)) {
                err_set(err, line, "cannot divide %s by %s", type_name(a),
                        type_name(b));
                return NULL;
            }
            if (!af && !bf) {
                if (bi == 0) {
                    err_set(err, line, "division by zero");
                    return NULL;
                }
                if (ai == LLONG_MIN && bi == -1) {
                    err_set(err, line, "integer overflow in `/`");
                    return NULL;
                }
                return value_int(arena, ai / bi);
            }
            if (bd == 0.0) {
                err_set(err, line, "division by zero");
                return NULL;
            }
            return value_float(arena, ad / bd);
        }
        case BIN_REM: {
            bool af, bf;
            long long ai, bi;
            double ad, bd;
            if (!as_num(a, &af, &ai, &ad) || !as_num(b, &bf, &bi, &bd)) {
                err_set(err, line, "cannot take %s modulo %s", type_name(a),
                        type_name(b));
                return NULL;
            }
            if (!af && !bf) {
                if (bi == 0) {
                    err_set(err, line, "modulo by zero");
                    return NULL;
                }
                if (ai == LLONG_MIN && bi == -1) {
                    err_set(err, line, "integer overflow in `%%`");
                    return NULL;
                }
                return value_int(arena, ai % bi);
            }
            if (bd == 0.0) {
                err_set(err, line, "modulo by zero");
                return NULL;
            }
            return value_float(arena, fmod(ad, bd));
        }
        case BIN_POW: {
            bool af, bf;
            long long ai, bi;
            double ad, bd;
            if (!as_num(a, &af, &ai, &ad) || !as_num(b, &bf, &bi, &bd)) {
                err_set(err, line, "cannot raise %s to %s", type_name(a),
                        type_name(b));
                return NULL;
            }
            if (!af && !bf) {
                if (bi < 0) {
                    return value_float(arena, pow(ad, bd));
                }
                if ((unsigned long long)bi > (unsigned long long)UINT32_MAX) {
                    err_set(err, line, "exponent is too large");
                    return NULL;
                }
                long long r;
                if (!checked_pow_i64(ai, (unsigned long long)bi, &r)) {
                    err_set(err, line, "integer overflow in `**`");
                    return NULL;
                }
                return value_int(arena, r);
            }
            return value_float(arena, pow(ad, bd));
        }
        case BIN_CONCAT:
            if (a->kind == V_STR && b->kind == V_STR) {
                Buf merged;
                buf_init(&merged);
                buf_put(&merged, a->as.string.data, a->as.string.len);
                buf_put(&merged, b->as.string.data, b->as.string.len);
                Value *v = value_string_n(arena, merged.data, merged.len);
                buf_free(&merged);
                return v;
            }
            err_set(err, line, "`^` expects two strings, got %s and %s",
                    type_name(a), type_name(b));
            return NULL;
        case BIN_CONS:
            if (b->kind == V_LIST) {
                size_t n = b->as.sequence.count + 1;
                Value **items = arena_alloc(arena, n * sizeof(Value *));
                items[0] = a;
                if (b->as.sequence.count) {
                    memcpy(items + 1, b->as.sequence.items,
                           b->as.sequence.count * sizeof(Value *));
                }
                return value_list(arena, items, n);
            }
            err_set(err, line, "`::` expects a list on the right, got %s",
                    type_name(b));
            return NULL;
        case BIN_EQ: {
            int same = values_equal(a, b, line, err);
            if (same < 0) return NULL;
            return value_bool(arena, same == 1);
        }
        case BIN_NE: {
            int same = values_equal(a, b, line, err);
            if (same < 0) return NULL;
            return value_bool(arena, same == 0);
        }
        case BIN_LT:
        case BIN_LE:
        case BIN_GT:
        case BIN_GE: {
            bool ok = false;
            int cmp = compare_values(a, b, line, err, &ok);
            if (!ok) return NULL;
            bool result = false;
            if (op == BIN_LT) result = cmp < 0;
            else if (op == BIN_LE) result = cmp <= 0;
            else if (op == BIN_GT) result = cmp > 0;
            else result = cmp >= 0;
            return value_bool(arena, result);
        }
        case BIN_AND:
        case BIN_OR:
            break;
    }
    return NULL;
}

static bool pattern_matches(Pattern *pat, Value *value, Env *frame, Arena *arena,
                            EmberError *err) {
    switch (pat->kind) {
        case PAT_WILD:
            return true;
        case PAT_VAR:
            env_bind(arena, frame, pat->name, value);
            return true;
        case PAT_INT:
            return value->kind == V_INT && value->as.integer == pat->integer;
        case PAT_FLOAT:
            return value->kind == V_FLOAT && value->as.number == pat->number;
        case PAT_STR:
            return value->kind == V_STR &&
                   value->as.string.len == pat->text_len &&
                   memcmp(value->as.string.data, pat->text, pat->text_len) == 0;
        case PAT_BOOL:
            return value->kind == V_BOOL &&
                   value->as.boolean == (pat->boolean != 0);
        case PAT_UNIT:
            return value->kind == V_UNIT;
        case PAT_TUPLE:
            if (value->kind != V_TUPLE ||
                value->as.sequence.count != pat->count) {
                return false;
            }
            for (size_t i = 0; i < pat->count; i++) {
                if (!pattern_matches(pat->items[i], value->as.sequence.items[i],
                                     frame, arena, err)) {
                    return false;
                }
            }
            return true;
        case PAT_LIST:
            if (value->kind != V_LIST ||
                value->as.sequence.count != pat->count) {
                return false;
            }
            for (size_t i = 0; i < pat->count; i++) {
                if (!pattern_matches(pat->items[i], value->as.sequence.items[i],
                                     frame, arena, err)) {
                    return false;
                }
            }
            return true;
        case PAT_CONS: {
            if (value->kind != V_LIST || value->as.sequence.count == 0) {
                return false;
            }
            if (!pattern_matches(pat->head, value->as.sequence.items[0], frame,
                                 arena, err)) {
                return false;
            }
            Value *tail = value_list(arena, value->as.sequence.items + 1,
                                     value->as.sequence.count - 1);
            return pattern_matches(pat->tail, tail, frame, arena, err);
        }
    }
    return false;
}

static Value *eval_expr(Expr *expr, Env *env, EvalCtx *ctx, EmberError *err) {
    switch (expr->kind) {
        case EX_INT:
            return value_int(ctx->arena, expr->as.integer);
        case EX_FLOAT:
            return value_float(ctx->arena, expr->as.number);
        case EX_STR:
            return value_string_n(ctx->arena, expr->as.string.text,
                                  expr->as.string.len);
        case EX_BOOL:
            return value_bool(ctx->arena, expr->as.boolean);
        case EX_UNIT:
            return value_unit(ctx->arena);
        case EX_VAR: {
            Value *v = env_lookup(env, expr->as.var);
            if (!v) {
                err_set(err, expr->line, "unbound variable `%s`",
                        expr->as.var);
                return NULL;
            }
            return v;
        }
        case EX_LIST:
        case EX_TUPLE: {
            size_t n = expr->as.sequence.count;
            Value **items = arena_alloc(ctx->arena,
                                        (n ? n : 1) * sizeof(Value *));
            for (size_t i = 0; i < n; i++) {
                Value *v = eval_expr(expr->as.sequence.items[i], env, ctx, err);
                if (!v) return NULL;
                items[i] = v;
            }
            return expr->kind == EX_LIST
                       ? value_list(ctx->arena, items, n)
                       : value_tuple(ctx->arena, items, n);
        }
        case EX_IF: {
            Value *cond = eval_expr(expr->as.if_expr.cond, env, ctx, err);
            if (!cond) return NULL;
            return eval_expr(truthy(cond) ? expr->as.if_expr.then_expr
                                          : expr->as.if_expr.else_expr,
                             env, ctx, err);
        }
        case EX_MATCH: {
            Value *value = eval_expr(expr->as.match_expr.scrutinee, env, ctx,
                                     err);
            if (!value) return NULL;
            for (size_t i = 0; i < expr->as.match_expr.count; i++) {
                Branch *branch = &expr->as.match_expr.branches[i];
                Env *frame = env_new(ctx->arena, env);
                if (!pattern_matches(branch->pattern, value, frame, ctx->arena,
                                     err)) {
                    continue;
                }
                if (branch->guard) {
                    Value *guard = eval_expr(branch->guard, frame, ctx, err);
                    if (!guard) return NULL;
                    if (!truthy(guard)) continue;
                }
                return eval_expr(branch->body, frame, ctx, err);
            }
            err_set(err, expr->line,
                    "non-exhaustive match: no branch matched the value");
            return NULL;
        }
        case EX_FUN: {
            Value *v = value_new(ctx->arena, V_CLOSURE);
            v->as.closure.params = expr->as.fun.params;
            v->as.closure.param_count = expr->as.fun.count;
            v->as.closure.body = expr->as.fun.body;
            v->as.closure.env = env;
            v->as.closure.applied.items = NULL;
            v->as.closure.applied.count = 0;
            return v;
        }
        case EX_LET: {
            Env *frame = env_new(ctx->arena, env);
            if (expr->as.let.rec) {
                env_bind(ctx->arena, frame, expr->as.let.name, value_unit(ctx->arena));
            }
            Value *bound;
            if (expr->as.let.param_count == 0) {
                bound = eval_expr(expr->as.let.value, frame, ctx, err);
                if (!bound) return NULL;
            } else {
                bound = value_new(ctx->arena, V_CLOSURE);
                bound->as.closure.params = expr->as.let.params;
                bound->as.closure.param_count = expr->as.let.param_count;
                bound->as.closure.body = expr->as.let.value;
                bound->as.closure.env = frame;
                bound->as.closure.applied.items = NULL;
                bound->as.closure.applied.count = 0;
            }
            env_bind(ctx->arena, frame, expr->as.let.name, bound);
            return eval_expr(expr->as.let.body, frame, ctx, err);
        }
        case EX_APPLY: {
            Value *fn = eval_expr(expr->as.apply.function, env, ctx, err);
            if (!fn) return NULL;
            Value *arg = eval_expr(expr->as.apply.argument, env, ctx, err);
            if (!arg) return NULL;
            return apply_value(fn, arg, expr->line, ctx, err);
        }
        case EX_UNARY: {
            Value *inner = eval_expr(expr->as.unary.inner, env, ctx, err);
            if (!inner) return NULL;
            if (expr->as.unary.op == UN_NOT) {
                return value_bool(ctx->arena, !truthy(inner));
            }
            if (inner->kind == V_INT) {
                if (inner->as.integer == LLONG_MIN) {
                    err_set(err, expr->line, "integer overflow in negation");
                    return NULL;
                }
                return value_int(ctx->arena, -inner->as.integer);
            }
            if (inner->kind == V_FLOAT) {
                return value_float(ctx->arena, -inner->as.number);
            }
            err_set(err, expr->line, "cannot negate a value of type %s",
                    type_name(inner));
            return NULL;
        }
        case EX_BINARY: {
            BinOp op = expr->as.binary.op;
            Value *left = eval_expr(expr->as.binary.left, env, ctx, err);
            if (!left) return NULL;
            if (op == BIN_AND) {
                if (!truthy(left)) return value_bool(ctx->arena, 0);
                Value *right = eval_expr(expr->as.binary.right, env, ctx, err);
                if (!right) return NULL;
                return value_bool(ctx->arena, truthy(right));
            }
            if (op == BIN_OR) {
                if (truthy(left)) return value_bool(ctx->arena, 1);
                Value *right = eval_expr(expr->as.binary.right, env, ctx, err);
                if (!right) return NULL;
                return value_bool(ctx->arena, truthy(right));
            }
            Value *right = eval_expr(expr->as.binary.right, env, ctx, err);
            if (!right) return NULL;
            return binop_value(ctx->arena, op, left, right, expr->line, ctx,
                               err);
        }
    }
    return NULL;
}

static Value *apply_value(Value *f, Value *arg, int line, EvalCtx *ctx,
                          EmberError *err) {
    if (f->kind == V_CLOSURE) {
        size_t n = f->as.closure.applied.count;
        Value **applied = arena_alloc(ctx->arena, (n + 1) * sizeof(Value *));
        if (n) {
            memcpy(applied, f->as.closure.applied.items, n * sizeof(Value *));
        }
        applied[n] = arg;
        if (n + 1 < f->as.closure.param_count) {
            Value *partial = value_new(ctx->arena, V_CLOSURE);
            partial->as.closure.params = f->as.closure.params;
            partial->as.closure.param_count = f->as.closure.param_count;
            partial->as.closure.body = f->as.closure.body;
            partial->as.closure.env = f->as.closure.env;
            partial->as.closure.applied.items = applied;
            partial->as.closure.applied.count = n + 1;
            return partial;
        }
        if (ctx->call_depth >= MAX_CALL_DEPTH) {
            err_set(err, line, "recursion limit reached (%d nested calls)",
                    MAX_CALL_DEPTH);
            return NULL;
        }
        ctx->call_depth++;
        Env *frame = env_new(ctx->arena, f->as.closure.env);
        for (size_t i = 0; i < f->as.closure.param_count; i++) {
            env_bind(ctx->arena, frame, f->as.closure.params[i], applied[i]);
        }
        Value *result = eval_expr(f->as.closure.body, frame, ctx, err);
        ctx->call_depth--;
        return result;
    }

    if (f->kind == V_BUILTIN) {
        const char *name = f->as.builtin.name;
        size_t arity = builtin_arity(name);
        size_t n = f->as.builtin.args.count;
        Value **args = arena_alloc(ctx->arena, (n + 1) * sizeof(Value *));
        if (n) memcpy(args, f->as.builtin.args.items, n * sizeof(Value *));
        args[n] = arg;
        size_t nargs = n + 1;

        if (nargs == 1 && arity > 1) {
            if (args[0]->kind == V_TUPLE) {
                if (args[0]->as.sequence.count == arity) {
                    return call_builtin(name, args[0]->as.sequence.items,
                                        arity, line, ctx, err);
                }
                err_set(err, line, "`%s` expects %zu argument(s), got %zu", name,
                        arity, args[0]->as.sequence.count);
                return NULL;
            }
        }
        if (nargs < arity) {
            Value *partial = value_builtin(ctx->arena, name, args, nargs);
            return partial;
        }
        return call_builtin(name, args, nargs, line, ctx, err);
    }

    err_set(err, line,
            "cannot apply a value of type %s; expected a function",
            type_name(f));
    return NULL;
}

static Value *ui_node(Arena *a, const char *tag, Value **fields, size_t n) {
    Value **items = arena_alloc(a, (n + 1) * sizeof(Value *));
    items[0] = value_string_n(a, tag, strlen(tag));
    for (size_t i = 0; i < n; i++) items[i + 1] = fields[i];
    return value_tuple(a, items, n + 1);
}

static int value_int_or(const Value *v, int fallback) {
    if (!v) return fallback;
    if (v->kind == V_INT) return (int)v->as.integer;
    if (v->kind == V_FLOAT) return (int)v->as.number;
    if (v->kind == V_STR) return atoi(v->as.string.data);
    return fallback;
}

static double value_num_or(const Value *v, double fallback) {
    if (!v) return fallback;
    if (v->kind == V_INT) return (double)v->as.integer;
    if (v->kind == V_FLOAT) return v->as.number;
    if (v->kind == V_STR) return atof(v->as.string.data);
    return fallback;
}

static bool serialize_value(Buf *out, const Value *v, int depth,
                            EmberError *err, int line) {
    if (depth > 64) {
        err_set(err, line, "value is nested too deeply to save");
        return false;
    }
    switch (v->kind) {
        case V_INT: buf_printf(out, "%lld", v->as.integer); return true;
        case V_FLOAT: {
            if (!isfinite(v->as.number)) {
                err_set(err, line, "cannot save a non-finite number");
                return false;
            }
            /* The lexer has no exponent syntax, so persist the same fixed
             * decimal form that `文字列` displays.  Append `.0` to integral
             * values so they are read back as floats, not 64-bit integers. */
            Buf text;
            buf_init(&text);
            float_to_buf(&text, v->as.number);
            bool has_dot = false;
            for (size_t i = 0; i < text.len; i++) {
                if (text.data[i] == '.') {
                    has_dot = true;
                    break;
                }
            }
            buf_put(out, text.data ? text.data : "", text.len);
            if (!has_dot) buf_puts(out, ".0");
            buf_free(&text);
            return true;
        }
        case V_STR:
            buf_putc(out, '"');
            for (size_t i = 0; i < v->as.string.len; i++) {
                unsigned char c = (unsigned char)v->as.string.data[i];
                switch (c) {
                    case '\\': buf_puts(out, "\\\\"); break;
                    case '"': buf_puts(out, "\\\""); break;
                    case '\n': buf_puts(out, "\\n"); break;
                    case '\t': buf_puts(out, "\\t"); break;
                    case '\r': buf_puts(out, "\\r"); break;
                    default: buf_putc(out, (char)c); break;
                }
            }
            buf_putc(out, '"');
            return true;
        case V_BOOL: buf_puts(out, v->as.boolean ? "真" : "偽"); return true;
        case V_UNIT: buf_puts(out, "()"); return true;
        case V_LIST:
        case V_TUPLE: {
            bool list = v->kind == V_LIST;
            buf_putc(out, list ? '[' : '(');
            for (size_t i = 0; i < v->as.sequence.count; i++) {
                if (i) buf_puts(out, ", ");
                if (!serialize_value(out, v->as.sequence.items[i], depth + 1,
                                     err, line)) {
                    return false;
                }
            }
            if (!list && v->as.sequence.count == 1) buf_putc(out, ',');
            buf_putc(out, list ? ']' : ')');
            return true;
        }
        case V_CLOSURE:
        case V_BUILTIN:
            err_set(err, line, "cannot save a function value");
            return false;
    }
    return false;
}

static bool read_source_file(const char *path, Buf *out) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char chunk[8192];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) buf_put(out, chunk, n);
    bool ok = !ferror(f);
    fclose(f);
    return ok;
}

static Value *load_literal_file(Arena *arena, const char *path, int line,
                                 EvalCtx *ctx, EmberError *err) {
    Buf src;
    buf_init(&src);
    if (!read_source_file(path, &src)) {
        buf_free(&src);
        return value_unit(arena);
    }
    Token *tokens = NULL;
    size_t count = 0;
    EmberError sub = {0};
    if (!lex_source(arena, src.data ? src.data : "", src.len, &tokens, &count,
                    &sub)) {
        buf_free(&src);
        err_set(err, line, "cannot parse `%s`: %s", path, sub.msg);
        return NULL;
    }
    Parser parser = {0};
    parser.arena = arena;
    parser.tokens = tokens;
    parser.count = count;
    parser.pos = 0;
    parser.nl_guard = 0;
    parser.err = &sub;
    Expr *expr = parse_expr(&parser, 0);
    if (!expr || parser.pos >= count || parser.tokens[parser.pos].kind != TK_EOF) {
        buf_free(&src);
        err_set(err, line, "`%s` must contain exactly one value", path);
        return NULL;
    }
    Env *env = root_env(arena);
    Buf sink;
    buf_init(&sink);
    EvalCtx local = *ctx;
    local.out = &sink;
    Value *value = eval_expr(expr, env, &local, &sub);
    buf_free(&sink);
    buf_free(&src);
    if (!value) {
        err_set(err, line, "cannot read `%s`: %s", path, sub.msg);
        return NULL;
    }
    return value;
}

static Value *call_builtin(const char *name, Value **args, size_t nargs,
                           int line, EvalCtx *ctx, EmberError *err) {
    size_t arity = builtin_arity(name);
    if (nargs != arity) {
        err_set(err, line, "`%s` expects %zu argument(s), got %zu", name, arity,
                nargs);
        return NULL;
    }
    Arena *arena = ctx->arena;

    if (strcmp(name, "表示") == 0) {
        display_value(ctx->out, args[0], 1);
        buf_putc(ctx->out, '\n');
        return value_unit(arena);
    }
    if (strcmp(name, "文字列") == 0) {
        Buf text;
        buf_init(&text);
        display_value(&text, args[0], 1);
        Value *v = value_string_n(arena, text.data ? text.data : "", text.len);
        buf_free(&text);
        return v;
    }
    if (strcmp(name, "整数") == 0) {
        Value *v = args[0];
        if (v->kind == V_INT) return v;
        if (v->kind == V_FLOAT) {
            double f = v->as.number;
            if (!isfinite(f)) {
                err_set(err, line,
                        "cannot convert a non-finite number to int");
                return NULL;
            }
            if (f >= 9223372036854775808.0 || f < -9223372036854775808.0) {
                err_set(err, line, "number is out of int range");
                return NULL;
            }
            return value_int(arena, (long long)f);
        }
        if (v->kind == V_STR) {
            char *tmp = arena_alloc(arena, v->as.string.len + 1);
            memcpy(tmp, v->as.string.data, v->as.string.len);
            tmp[v->as.string.len] = '\0';
            char *p = tmp;
            while (*p && isspace((unsigned char)*p)) p++;
            char *end = p + strlen(p);
            while (end > p && isspace((unsigned char)end[-1])) *--end = '\0';
            char *parse_end = NULL;
            errno = 0;
            long long n = strtoll(p, &parse_end, 10);
            if (p[0] == '\0' || parse_end == p || *parse_end != '\0' ||
                errno == ERANGE) {
                err_set(err, line, "cannot convert string `%.*s` to int",
                        (int)v->as.string.len, v->as.string.data);
                return NULL;
            }
            return value_int(arena, n);
        }
        if (v->kind == V_BOOL) return value_int(arena, v->as.boolean ? 1 : 0);
        err_set(err, line, "cannot convert %s to int", type_name(v));
        return NULL;
    }
    if (strcmp(name, "小数") == 0) {
        Value *v = args[0];
        if (v->kind == V_FLOAT) return v;
        if (v->kind == V_INT) return value_float(arena, (double)v->as.integer);
        if (v->kind == V_STR) {
            char *tmp = arena_alloc(arena, v->as.string.len + 1);
            memcpy(tmp, v->as.string.data, v->as.string.len);
            tmp[v->as.string.len] = '\0';
            char *p = tmp;
            while (*p && isspace((unsigned char)*p)) p++;
            char *end = p + strlen(p);
            while (end > p && isspace((unsigned char)end[-1])) *--end = '\0';
            char *parse_end = NULL;
            errno = 0;
            double f = strtod(p, &parse_end);
            if (p[0] == '\0' || parse_end == p || *parse_end != '\0') {
                err_set(err, line, "cannot convert string `%.*s` to float",
                        (int)v->as.string.len, v->as.string.data);
                return NULL;
            }
            return value_float(arena, f);
        }
        err_set(err, line, "cannot convert %s to float", type_name(v));
        return NULL;
    }
    if (strcmp(name, "長さ") == 0) {
        if (args[0]->kind == V_LIST)
            return value_int(arena, (long long)args[0]->as.sequence.count);
        if (args[0]->kind == V_STR)
            return value_int(arena,
                             (long long)utf8_count(args[0]->as.string.data,
                                                   args[0]->as.string.len));
        err_set(err, line, "`長さ` expects a list or string, got %s",
                type_name(args[0]));
        return NULL;
    }
    if (strcmp(name, "先頭") == 0) {
        if (args[0]->kind != V_LIST) {
            err_set(err, line, "`先頭` expects a list, got %s",
                    type_name(args[0]));
            return NULL;
        }
        if (args[0]->as.sequence.count == 0) {
            err_set(err, line, "`先頭` of an empty list");
            return NULL;
        }
        return args[0]->as.sequence.items[0];
    }
    if (strcmp(name, "残り") == 0) {
        if (args[0]->kind == V_LIST) {
            if (args[0]->as.sequence.count == 0) {
                err_set(err, line, "`残り` of an empty list");
                return NULL;
            }
            return value_list(arena, args[0]->as.sequence.items + 1,
                              args[0]->as.sequence.count - 1);
        }
        if (args[0]->kind == V_STR) {
            size_t i = 0;
            uint32_t cp = 0;
            if (utf8_decode((const unsigned char *)args[0]->as.string.data,
                            args[0]->as.string.len, &i, &cp)) {
                return value_string_n(arena, args[0]->as.string.data + i,
                                      args[0]->as.string.len - i);
            }
            return value_string_n(arena, "", 0);
        }
        err_set(err, line, "`残り` expects a list, got %s",
                type_name(args[0]));
        return NULL;
    }
    if (strcmp(name, "範囲") == 0) {
        Value *start_v = expect_int(args[0], line, "範囲", err);
        if (!start_v) return NULL;
        Value *end_v = expect_int(args[1], line, "範囲", err);
        if (!end_v) return NULL;
        long long start = start_v->as.integer;
        long long end = end_v->as.integer;
        if (end <= start) return value_list(arena, NULL, 0);
        unsigned long long count =
            (unsigned long long)end - (unsigned long long)start;
        if (count > MAX_RANGE_ITEMS) {
            err_set(err, line, "`範囲` is limited to 1000000 elements");
            return NULL;
        }
        Value **items = arena_alloc(arena, count * sizeof(Value *));
        long long n = start;
        for (unsigned long long i = 0; i < count; i++, n++) {
            items[i] = value_int(arena, n);
        }
        return value_list(arena, items, count);
    }
    if (strcmp(name, "写像") == 0) {
        Value *v = expect_list(args[1], line, "写像", err);
        if (!v) return NULL;
        size_t n = v->as.sequence.count;
        Value **items = arena_alloc(arena, (n ? n : 1) * sizeof(Value *));
        for (size_t i = 0; i < n; i++) {
            Value *mapped = apply_value(args[0], v->as.sequence.items[i], line,
                                        ctx, err);
            if (!mapped) return NULL;
            items[i] = mapped;
        }
        return value_list(arena, items, n);
    }
    if (strcmp(name, "選別") == 0) {
        Value *v = expect_list(args[1], line, "選別", err);
        if (!v) return NULL;
        size_t n = v->as.sequence.count;
        Value **items = arena_alloc(arena, (n ? n : 1) * sizeof(Value *));
        size_t out_n = 0;
        for (size_t i = 0; i < n; i++) {
            Value *keep = apply_value(args[0], v->as.sequence.items[i], line,
                                      ctx, err);
            if (!keep) return NULL;
            if (truthy(keep)) items[out_n++] = v->as.sequence.items[i];
        }
        return value_list(arena, items, out_n);
    }
    if (strcmp(name, "畳込") == 0) {
        Value *acc = args[1];
        Value *v = expect_list(args[2], line, "畳込", err);
        if (!v) return NULL;
        for (size_t i = 0; i < v->as.sequence.count; i++) {
            Value *step = apply_value(args[0], acc, line, ctx, err);
            if (!step) return NULL;
            acc = apply_value(step, v->as.sequence.items[i], line, ctx, err);
            if (!acc) return NULL;
        }
        return acc;
    }
    if (strcmp(name, "絶対値") == 0) {
        if (args[0]->kind == V_INT) {
            if (args[0]->as.integer == LLONG_MIN) {
                err_set(err, line, "integer overflow in `絶対値`");
                return NULL;
            }
            long long n = args[0]->as.integer;
            return value_int(arena, n < 0 ? -n : n);
        }
        if (args[0]->kind == V_FLOAT)
            return value_float(arena, fabs(args[0]->as.number));
        err_set(err, line, "`絶対値` expects a number, got %s",
                type_name(args[0]));
        return NULL;
    }
    if (strcmp(name, "床") == 0) {
        if (args[0]->kind == V_INT) return args[0];
        if (args[0]->kind == V_FLOAT) {
            double f = args[0]->as.number;
            if (!isfinite(f)) {
                err_set(err, line, "`床` of a non-finite number");
                return NULL;
            }
            double v = floor(f);
            if (v >= 9223372036854775808.0 || v < -9223372036854775808.0) {
                err_set(err, line, "`床` result is out of int range");
                return NULL;
            }
            return value_int(arena, (long long)v);
        }
        err_set(err, line, "`床` expects a number, got %s", type_name(args[0]));
        return NULL;
    }
    if (strcmp(name, "平方根") == 0) {
        if (args[0]->kind == V_INT) {
            if (args[0]->as.integer < 0) {
                err_set(err, line, "`平方根` of a negative number");
                return NULL;
            }
            return value_float(arena, sqrt((double)args[0]->as.integer));
        }
        if (args[0]->kind == V_FLOAT) {
            if (args[0]->as.number < 0.0) {
                err_set(err, line, "`平方根` of a negative number");
                return NULL;
            }
            return value_float(arena, sqrt(args[0]->as.number));
        }
        err_set(err, line, "`平方根` expects a number, got %s",
                type_name(args[0]));
        return NULL;
    }
    if (strcmp(name, "最大") == 0 || strcmp(name, "最小") == 0) {
        bool ok = false;
        int cmp = compare_values(args[0], args[1], line, err, &ok);
        if (!ok) return NULL;
        bool take_first = strcmp(name, "最大") == 0 ? cmp >= 0 : cmp <= 0;
        return take_first ? args[0] : args[1];
    }
    if (strcmp(name, "逆順") == 0) {
        if (args[0]->kind == V_LIST) {
            size_t n = args[0]->as.sequence.count;
            Value **items = arena_alloc(arena, (n ? n : 1) * sizeof(Value *));
            for (size_t i = 0; i < n; i++) {
                items[i] = args[0]->as.sequence.items[n - 1 - i];
            }
            return value_list(arena, items, n);
        }
        if (args[0]->kind == V_STR) {
            Buf reversed;
            buf_init(&reversed);
            size_t n = utf8_count(args[0]->as.string.data,
                                  args[0]->as.string.len);
            size_t *starts = arena_alloc(arena, (n ? n : 1) * sizeof(size_t));
            size_t i = 0, k = 0;
            while (i < args[0]->as.string.len) {
                starts[k++] = i;
                uint32_t cp;
                if (!utf8_decode((const unsigned char *)args[0]->as.string.data,
                                 args[0]->as.string.len, &i, &cp)) {
                    i++;
                }
            }
            for (size_t j = n; j > 0; j--) {
                size_t begin = starts[j - 1];
                size_t end = (j < n) ? starts[j] : args[0]->as.string.len;
                buf_put(&reversed, args[0]->as.string.data + begin,
                        end - begin);
            }
            Value *v = value_string_n(arena, reversed.data ? reversed.data : "",
                                      reversed.len);
            buf_free(&reversed);
            return v;
        }
        err_set(err, line, "`逆順` expects a list or string, got %s",
                type_name(args[0]));
        return NULL;
    }
    if (strcmp(name, "連結") == 0) {
        if (args[0]->kind == V_LIST && args[1]->kind == V_LIST) {
            size_t n = args[0]->as.sequence.count + args[1]->as.sequence.count;
            Value **items = arena_alloc(arena, (n ? n : 1) * sizeof(Value *));
            if (args[0]->as.sequence.count) {
                memcpy(items, args[0]->as.sequence.items,
                       args[0]->as.sequence.count * sizeof(Value *));
            }
            if (args[1]->as.sequence.count) {
                memcpy(items + args[0]->as.sequence.count,
                       args[1]->as.sequence.items,
                       args[1]->as.sequence.count * sizeof(Value *));
            }
            return value_list(arena, items, n);
        }
        if (args[0]->kind == V_STR && args[1]->kind == V_STR) {
            Buf merged;
            buf_init(&merged);
            buf_put(&merged, args[0]->as.string.data, args[0]->as.string.len);
            buf_put(&merged, args[1]->as.string.data, args[1]->as.string.len);
            Value *v = value_string_n(arena, merged.data ? merged.data : "",
                                      merged.len);
            buf_free(&merged);
            return v;
        }
        err_set(err, line,
                "`連結` expects two lists or two strings, got %s and %s",
                type_name(args[0]), type_name(args[1]));
        return NULL;
    }

    if (strcmp(name, "丸") == 0) {
        if (args[0]->kind == V_INT) return args[0];
        if (args[0]->kind == V_FLOAT) {
            double f = args[0]->as.number;
            if (!isfinite(f)) {
                err_set(err, line, "`丸` of a non-finite number");
                return NULL;
            }
            if (f >= 9223372036854775808.0 || f < -9223372036854775808.0) {
                err_set(err, line, "`丸` result is out of int range");
                return NULL;
            }
            return value_int(arena, (long long)llround(f));
        }
        err_set(err, line, "`丸` expects a number, got %s", type_name(args[0]));
        return NULL;
    }
    if (strcmp(name, "日付") == 0) {
        time_t now = time(NULL);
        struct tm tmv;
        localtime_r(&now, &tmv);
        char text[32];
        (void)strftime(text, sizeof(text), "%Y-%m-%d", &tmv);
        return value_string_n(arena, text, strlen(text));
    }
    if (strcmp(name, "保存") == 0) {
        if (args[1]->kind != V_STR) {
            err_set(err, line, "`保存` expects a path string");
            return NULL;
        }
        Buf text;
        buf_init(&text);
        if (!serialize_value(&text, args[0], 0, err, line)) {
            buf_free(&text);
            return NULL;
        }
        char *path = arena_alloc(arena, args[1]->as.string.len + 1);
        memcpy(path, args[1]->as.string.data, args[1]->as.string.len);
        path[args[1]->as.string.len] = '\0';
        FILE *f = fopen(path, "wb");
        if (!f) {
            err_set(err, line, "cannot write `%s`: %s", path, strerror(errno));
            buf_free(&text);
            return NULL;
        }
        if (text.len) (void)fwrite(text.data, 1, text.len, f);
        if (fclose(f) != 0) {
            err_set(err, line, "cannot write `%s`: %s", path, strerror(errno));
            buf_free(&text);
            return NULL;
        }
        buf_free(&text);
        return value_unit(arena);
    }
    if (strcmp(name, "読込") == 0) {
        if (args[0]->kind != V_STR) {
            err_set(err, line, "`読込` expects a path string");
            return NULL;
        }
        char *path = arena_alloc(arena, args[0]->as.string.len + 1);
        memcpy(path, args[0]->as.string.data, args[0]->as.string.len);
        path[args[0]->as.string.len] = '\0';
        return load_literal_file(arena, path, line, ctx, err);
    }
    if (strcmp(name, "頁") == 0) {
        Value *f[3] = {args[0], args[1], args[2]};
        return ui_node(arena, "頁", f, 3);
    }
    if (strcmp(name, "題") == 0) {
        Value *f[1] = {args[0]};
        return ui_node(arena, "題", f, 1);
    }
    if (strcmp(name, "副") == 0) {
        Value *f[1] = {args[0]};
        return ui_node(arena, "副", f, 1);
    }
    if (strcmp(name, "文") == 0) {
        Value *f[2] = {args[0], args[1]};
        return ui_node(arena, "文", f, 2);
    }
    if (strcmp(name, "小") == 0) {
        Value *f[2] = {args[0], args[1]};
        return ui_node(arena, "小", f, 2);
    }
    if (strcmp(name, "縦") == 0) {
        Value *f[1] = {args[0]};
        return ui_node(arena, "縦", f, 1);
    }
    if (strcmp(name, "横") == 0) {
        Value *f[1] = {args[0]};
        return ui_node(arena, "横", f, 1);
    }
    if (strcmp(name, "枠") == 0) {
        Value *f[2] = {args[0], args[1]};
        return ui_node(arena, "枠", f, 2);
    }
    if (strcmp(name, "指標") == 0) {
        Value *f[5] = {args[0], args[1], args[2], args[3], args[4]};
        return ui_node(arena, "指標", f, 5);
    }
    if (strcmp(name, "表") == 0) {
        Value *f[2] = {args[0], args[1]};
        return ui_node(arena, "表", f, 2);
    }
    if (strcmp(name, "棒") == 0) {
        Value *f[2] = {args[0], args[1]};
        return ui_node(arena, "棒", f, 2);
    }
    if (strcmp(name, "折") == 0) {
        Value *f[2] = {args[0], args[1]};
        return ui_node(arena, "折", f, 2);
    }
    if (strcmp(name, "環") == 0) {
        Value *f[3] = {args[0], args[1], args[2]};
        return ui_node(arena, "環", f, 3);
    }
    if (strcmp(name, "進") == 0) {
        Value *f[3] = {args[0], args[1], args[2]};
        return ui_node(arena, "進", f, 3);
    }
    if (strcmp(name, "釦") == 0) {
        Value *f[3] = {args[0], args[1], args[2]};
        return ui_node(arena, "釦", f, 3);
    }
    if (strcmp(name, "区") == 0) {
        Value *f[1] = {args[0]};
        return ui_node(arena, "区", f, 1);
    }
    if (strcmp(name, "標") == 0) {
        Value *f[2] = {args[0], args[1]};
        return ui_node(arena, "標", f, 2);
    }
    if (strcmp(name, "貼") == 0) {
        Value *f[2] = {args[0], args[1]};
        return ui_node(arena, "貼", f, 2);
    }

    err_set(err, line, "unknown builtin `%s`", name);
    return NULL;
}

static Value *make_binding_value(Expr *body, char **params, size_t param_count,
                                 Env *env, EvalCtx *ctx, EmberError *err) {
    if (param_count == 0) {
        return eval_expr(body, env, ctx, err);
    }
    Value *closure = value_new(ctx->arena, V_CLOSURE);
    closure->as.closure.params = params;
    closure->as.closure.param_count = param_count;
    closure->as.closure.body = body;
    closure->as.closure.env = env;
    closure->as.closure.applied.items = NULL;
    closure->as.closure.applied.count = 0;
    return closure;
}

static bool exec_top_let(Env **current, Env *root, const char *name,
                         char **params, size_t param_count, Expr *body, int rec,
                         EvalCtx *ctx, EmberError *err) {
    Arena *arena = ctx->arena;
    if (env_lookup(*current, name) != NULL) {
        Env *frame = env_new(arena, *current);
        if (rec) env_bind(arena, frame, name, value_unit(arena));
        Value *value =
            make_binding_value(body, params, param_count, frame, ctx, err);
        if (!value) return false;
        env_bind(arena, frame, name, value);
        *current = frame;
        return true;
    }
    if (rec) {
        Env *frame = env_new(arena, *current);
        env_bind(arena, frame, name, value_unit(arena));
        Value *value =
            make_binding_value(body, params, param_count, frame, ctx, err);
        if (!value) return false;
        env_bind(arena, frame, name, value);
        env_bind(arena, root, name, value);
    } else {
        Value *value =
            make_binding_value(body, params, param_count, *current, ctx, err);
        if (!value) return false;
        env_bind(arena, root, name, value);
    }
    return true;
}

static char *g_scene_name = NULL;
static Env *g_source_env = NULL;

static bool parse_source(Arena *arena, const char *source, size_t source_len,
                         Program *program, EmberError *err) {
    Token *tokens = NULL;
    size_t token_count = 0;
    if (!lex_source(arena, source, source_len, &tokens, &token_count, err)) {
        return false;
    }
    Parser parser = {0};
    parser.arena = arena;
    parser.tokens = tokens;
    parser.count = token_count;
    parser.pos = 0;
    parser.nl_guard = 0;
    parser.err = err;
    bool parsed = parse_program(&parser, program);
    free(tokens);
    return parsed;
}

/* Execute a parsed program in an existing environment.  `print_values` is set
 * by the REPL so that a bare expression shows its value; the file runner keeps
 * the default behaviour of discarding expression results. */
static bool eval_program(Arena *arena, Env *root, Env **current,
                         const Program *program, Buf *out, EmberError *err,
                         int print_values) {
    EvalCtx ctx = {0};
    ctx.arena = arena;
    ctx.out = out;
    ctx.call_depth = 0;

    for (size_t i = 0; i < program->count; i++) {
        const Item *item = &program->items[i];
        if (item->is_let) {
            if (!exec_top_let(current, root, item->name, item->params,
                              item->param_count, item->body, item->rec, &ctx,
                              err)) {
                return false;
            }
            if (item->scene) {
                free(g_scene_name);
                g_scene_name = xstrdup(item->name);
            }
        } else {
            Value *value = eval_expr(item->body, *current, &ctx, err);
            if (!value) return false;
            if (print_values && value->kind != V_UNIT) {
                buf_puts(out, "=> ");
                display_value(out, value, 0);
                buf_putc(out, '\n');
            }
        }
    }
    g_source_env = *current;
    return true;
}

static bool run_source(Arena *arena, const char *source, size_t source_len,
                       Buf *out, EmberError *err) {
    Program program = {0};
    if (!parse_source(arena, source, source_len, &program, err)) return false;

    if (g_scene_name) {
        free(g_scene_name);
        g_scene_name = NULL;
    }
    g_source_env = NULL;
    Env *root = root_env(arena);
    Env *current = root;
    return eval_program(arena, root, &current, &program, out, err, 0);
}



/* ------------------------------------------------------------------------- */
/* Embedded examples                                                         */
/* ------------------------------------------------------------------------- */

typedef struct {
    const char *name;
    const char *title;
    const char *source;
} Sample;

static const Sample SAMPLES[4] = {
    {
        "hello.emb",
        "光輪への挨拶",
        "(* Ember 信号 01 — 光輪への挨拶。 *)\n"
        "束縛 名前 = \"Ember\"\n"
        "束縛 版 = 0.5\n"
        "束縛 挨拶 誰 = \"こんにちは、\" ^ 誰 ^ \"！\"\n"
        "\n"
        "表示 (挨拶 名前)\n"
        "表示 (\"版 \" ^ 文字列 版)\n"
        "表示 (文字列 (7 * 6))\n"
        "表示 (文字列 (2 ** 10))\n",
    },
    {
        "patterns.emb",
        "構造の焦点",
        "(* 構造の焦点: リスト、組、但しガード、ワイルドカード。 *)\n"
        "束縛 分類 xs =\n"
        "  一致 xs 対象\n"
        "  | [] -> \"空\"\n"
        "  | [x] -> \"単一 \" ^ 文字列 x\n"
        "  | a :: b :: _ -> \"複数、先頭 \" ^ 文字列 a ^ \"/\" ^ 文字列 b\n"
        "\n"
        "束縛 記述 対 =\n"
        "  一致 対 対象\n"
        "  | (0, 0) -> \"原点\"\n"
        "  | (x, 0) -> \"x軸 \" ^ 文字列 x\n"
        "  | (0, y) -> \"y軸 \" ^ 文字列 y\n"
        "  | (x, y) 但し x = y -> \"対角 \" ^ 文字列 x\n"
        "  | (x, y) -> \"点 \" ^ 文字列 x ^ \",\" ^ 文字列 y\n"
        "\n"
        "表示 (分類 無)\n"
        "表示 (分類 [9])\n"
        "表示 (分類 [2, 4, 6])\n"
        "表示 (記述 (0, 0))\n"
        "表示 (記述 (0, 5))\n"
        "表示 (記述 (3, 3))\n"
        "表示 (記述 (2, 7))\n",
    },
    {
        "recursion.emb",
        "再帰の再帰",
        "(* 数と cons リスト上の再帰。 *)\n"
        "束縛 再帰 階乗 n =\n"
        "  もし n <= 1 ならば 1 そうでなければ n * 階乗 (n - 1)\n"
        "\n"
        "束縛 再帰 フィボ n =\n"
        "  もし n < 2 ならば n そうでなければ フィボ (n - 1) + フィボ (n - 2)\n"
        "\n"
        "束縛 再帰 合計 xs =\n"
        "  一致 xs 対象\n"
        "  | [] -> 0\n"
        "  | x :: 残 -> x + 合計 残\n"
        "\n"
        "表示 (\"階乗 10 = \" ^ 文字列 (階乗 10))\n"
        "表示 (\"フィボ 12 = \" ^ 文字列 (フィボ 12))\n"
        "表示 (\"合計 = \" ^ 文字列 (合計 [1, 2, 3, 4, 5]))\n",
    },
    {
        "closures.emb",
        "閉包と高階",
        "(* 閉包、高階内建、部分適用。 *)\n"
        "束縛 加算器 n = 関数 x -> x + n\n"
        "束縛 増 = 加算器 1\n"
        "束縛 歩 = 加算器 10\n"
        "\n"
        "束縛 再帰 写像 f xs =\n"
        "  一致 xs 対象\n"
        "  | [] -> []\n"
        "  | x :: 残 -> f x :: 写像 f 残\n"
        "\n"
        "束縛 数並 = [1, 2, 3, 4, 5]\n"
        "束縛 平方 = 写像 (関数 x -> x * x) 数並\n"
        "\n"
        "表示 (文字列 (増 41))\n"
        "表示 (文字列 (歩 32))\n"
        "表示 (文字列 平方)\n"
        "表示 (\"偶数 \" ^ 文字列 (選別 (関数 x -> x % 2 = 0) 数並))\n"
        "表示 (\"合計 \" ^ 文字列 (畳込 (関数 acc x -> acc + x) 0 数並))\n"
        "表示 (\"範囲 \" ^ 文字列 (範囲 (1, 6)))\n"
        "表示 (\"逆順 \" ^ 文字列 (逆順 数並))\n",
    },
};

/* ------------------------------------------------------------------------- */
/* Ember Browser — declarative UI renderer                                   */
/*                                                                           */
/* The language's UI descriptors are plain tuples (tag, fields...).  This    */
/* section measures and paints that tree into a Core Graphics canvas.  No    */
/* HTML, CSS, JavaScript, WebView or native controls are involved: only the  */
/* Ember tree and this immediate-mode renderer.                              */
/* ------------------------------------------------------------------------- */

#if defined(__APPLE__)

typedef struct {
    float x, y, w, h;
    Value *command;
    int kind; /* 0 button, 1 menu */
} BrHit;

typedef struct {
    CGContextRef cg;
    Arena *arena;
    float w, h;
    float clip_y, clip_h;
    BrHit *hits;
    size_t hit_count, hit_cap;
    float scroll;
    int has_clip;
} BrCanvas;

typedef struct {
    const char *start;
    size_t len;
} BrSlice;

#define BR_SIDEBAR 232.0f
#define BR_TOPBAR 46.0f
#define BR_STATUS 28.0f
#define BR_GAP 14.0f
#define BR_PAD 28.0f

static CGColorRef br_colors[64];
static char br_color_keys[64][16];
static int br_color_count = 0;

static const struct { const char *name; const char *hex; } BR_PALETTE[] = {
    {"bg", "F4EFE5"},       {"paper", "FBF8F1"},   {"card", "FFFDF8"},
    {"ink", "241F1A"},      {"muted", "7C7265"},   {"faint", "A2947F"},
    {"line", "E3D8C8"},     {"accent", "B45537"},  {"accentSoft", "F2E3DA"},
    {"sage", "5F7A5D"},     {"sageSoft", "E6EDE2"}, {"gold", "B5843C"},
    {"goldSoft", "F4E9D3"}, {"rose", "A8574E"},    {"roseSoft", "F3E2E0"},
    {"sky", "5C7685"},      {"skySoft", "E3EBEF"}, {"dark", "1E1C19"},
    {"sidebar", "242821"},  {"cream", "F1E8D9"},   {"white", "FFFFFF"},
    {"shadow", "000000"},   {"plum", "76506A"},    {"plumSoft", "EEE4EC"},
};

static CGColorRef br_make_color_hex(const char *hex) {
    unsigned r = 0, g = 0, b = 0;
    if (hex[0] == '#') hex++;
    if (strlen(hex) < 6) return NULL;
    char part[3] = {hex[0], hex[1], 0};
    r = (unsigned)strtoul(part, NULL, 16);
    part[0] = hex[2]; part[1] = hex[3];
    g = (unsigned)strtoul(part, NULL, 16);
    part[0] = hex[4]; part[1] = hex[5];
    b = (unsigned)strtoul(part, NULL, 16);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGFloat comps[4] = {r / 255.0, g / 255.0, b / 255.0, 1.0};
    CGColorRef color = CGColorCreate(cs, comps);
    CGColorSpaceRelease(cs);
    return color;
}

static CGColorRef br_color(const char *name) {
    if (!name) name = "ink";
    if (name[0] == '#') {
        static char last_hex[16];
        static CGColorRef last = NULL;
        if (last && strcmp(last_hex, name) == 0) return last;
        snprintf(last_hex, sizeof(last_hex), "%s", name);
        if (last) CGColorRelease(last);
        last = br_make_color_hex(name);
        return last;
    }
    for (int i = 0; i < br_color_count; i++) {
        if (strcmp(br_color_keys[i], name) == 0) return br_colors[i];
    }
    const char *hex = NULL;
    for (size_t i = 0; i < sizeof(BR_PALETTE) / sizeof(BR_PALETTE[0]); i++) {
        if (strcmp(BR_PALETTE[i].name, name) == 0) {
            hex = BR_PALETTE[i].hex;
            break;
        }
    }
    if (!hex) hex = BR_PALETTE[3].hex;
    CGColorRef color = br_make_color_hex(hex);
    if (br_color_count < 64) {
        snprintf(br_color_keys[br_color_count], 16, "%s", name);
        br_colors[br_color_count++] = color;
    }
    return color;
}

static CGColorRef br_alpha(CGColorRef color, CGFloat alpha) {
    return CGColorCreateCopyWithAlpha(color, alpha);
}

static void br_fill_color(BrCanvas *c, CGColorRef color) {
    CGContextSetFillColorWithColor(c->cg, color);
}

static void br_stroke_color(BrCanvas *c, CGColorRef color, CGFloat width) {
    CGContextSetStrokeColorWithColor(c->cg, color);
    CGContextSetLineWidth(c->cg, width);
}

static CGRect br_rect(BrCanvas *c, float x, float y, float w, float h) {
    return CGRectMake(x, c->h - y - h, w, h);
}

static void br_rect_fill(BrCanvas *c, float x, float y, float w, float h,
                         CGColorRef color) {
    br_fill_color(c, color);
    CGContextFillRect(c->cg, br_rect(c, x, y, w, h));
}

static void br_round_fill(BrCanvas *c, float x, float y, float w, float h,
                          float radius, CGColorRef color) {
    CGPathRef path = CGPathCreateWithRoundedRect(br_rect(c, x, y, w, h),
                                                 radius, radius, NULL);
    br_fill_color(c, color);
    CGContextAddPath(c->cg, path);
    CGContextFillPath(c->cg);
    CGPathRelease(path);
}

static void br_round_stroke(BrCanvas *c, float x, float y, float w, float h,
                            float radius, CGColorRef color, float line) {
    CGPathRef path = CGPathCreateWithRoundedRect(br_rect(c, x, y, w, h),
                                                 radius, radius, NULL);
    br_stroke_color(c, color, line);
    CGContextAddPath(c->cg, path);
    CGContextStrokePath(c->cg);
    CGPathRelease(path);
}

static void br_shadow(BrCanvas *c, float blur, float alpha) {
    CGColorRef shadow = br_alpha(br_color("shadow"), alpha);
    CGContextSetShadowWithColor(c->cg, CGSizeMake(0, -2), blur, shadow);
    CGColorRelease(shadow);
}

static void br_no_shadow(BrCanvas *c) {
    CGContextSetShadowWithColor(c->cg, CGSizeZero, 0, NULL);
}

static void br_line(BrCanvas *c, float x1, float y1, float x2, float y2,
                    CGColorRef color, float width) {
    br_stroke_color(c, color, width);
    CGContextMoveToPoint(c->cg, x1, c->h - y1);
    CGContextAddLineToPoint(c->cg, x2, c->h - y2);
    CGContextStrokePath(c->cg);
}

static void br_circle(BrCanvas *c, float cx, float cy, float radius,
                      CGColorRef color, int fill) {
    CGContextAddArc(c->cg, cx, c->h - cy, radius, 0, (CGFloat)M_PI * 2, 0);
    if (fill) {
        br_fill_color(c, color);
        CGContextFillPath(c->cg);
    } else {
        br_stroke_color(c, color, 1.0);
        CGContextStrokePath(c->cg);
    }
}

static void br_clip(BrCanvas *c, float x, float y, float w, float h) {
    if (c->has_clip) CGContextRestoreGState(c->cg);
    CGContextSaveGState(c->cg);
    CGContextClipToRect(c->cg, br_rect(c, x, y, w, h));
    c->has_clip = 1;
}

static void br_unclip(BrCanvas *c) {
    if (c->has_clip) CGContextRestoreGState(c->cg);
    c->has_clip = 0;
}

static void br_hit(BrCanvas *c, float x, float y, float w, float h,
                   Value *command, int kind) {
    if (!command) return;
    if (c->hit_count == c->hit_cap) {
        c->hit_cap = c->hit_cap ? c->hit_cap * 2 : 32;
        c->hits = xrealloc(c->hits, c->hit_cap * sizeof(BrHit));
    }
    BrHit *hit = &c->hits[c->hit_count++];
    hit->x = x; hit->y = y; hit->w = w; hit->h = h;
    hit->command = command;
    hit->kind = kind;
}

/* ---------------------------------------------------------------- fonts */

typedef struct {
    float size;
    int bold;
    int serif;
    CTFontRef font;
} BrFont;

static BrFont br_fonts[64];
static int br_font_count = 0;

static CTFontRef br_font(float size, int bold, int serif) {
    for (int i = 0; i < br_font_count; i++) {
        if (fabsf(br_fonts[i].size - size) < 0.01f &&
            br_fonts[i].bold == bold && br_fonts[i].serif == serif) {
            return br_fonts[i].font;
        }
    }
    const char *name;
    if (serif) name = bold ? "STSongti-SC-Bold" : "STSongti-SC-Regular";
    else name = bold ? "PingFangSC-Semibold" : "PingFangSC-Regular";
    CFStringRef cfname = CFStringCreateWithCString(NULL, name,
                                                   kCFStringEncodingUTF8);
    CTFontRef font = CTFontCreateWithName(cfname, size, NULL);
    CFRelease(cfname);
    if (!font) {
        font = CTFontCreateWithName(CFSTR("Helvetica"), size, NULL);
    }
    if (font && br_font_count < 64) {
        br_fonts[br_font_count].size = size;
        br_fonts[br_font_count].bold = bold;
        br_fonts[br_font_count].serif = serif;
        br_fonts[br_font_count].font = font;
        br_font_count++;
    }
    return font;
}

static CTLineRef br_line_for(const char *text, size_t len, float size,
                             int bold, int serif, CGColorRef color,
                             float *ascent, float *descent) {
    CFStringRef string = CFStringCreateWithBytes(NULL, (const UInt8 *)text,
                                                 (CFIndex)len,
                                                 kCFStringEncodingUTF8, false);
    if (!string) return NULL;
    CFMutableAttributedStringRef attr =
        CFAttributedStringCreateMutable(NULL, 0);
    CFAttributedStringReplaceString(attr, CFRangeMake(0, 0), string);
    CFRelease(string);
    CFStringRef keys[2] = {kCTFontAttributeName, kCTForegroundColorAttributeName};
    CFTypeRef values[2] = {br_font(size, bold, serif), color};
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, (const void **)keys,
                                               (const void **)values, 2,
                                               &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringSetAttributes(attr, CFRangeMake(0, CFAttributedStringGetLength(attr)),
                                    attrs, false);
    CFRelease(attrs);
    CTLineRef line = CTLineCreateWithAttributedString(attr);
    CFRelease(attr);
    if (ascent || descent) {
        CGFloat a = 0, d = 0, l = 0;
        CTLineGetTypographicBounds(line, &a, &d, &l);
        if (ascent) *ascent = (float)a;
        if (descent) *descent = (float)d;
    }
    return line;
}

static float br_measure_text(const char *text, size_t len, float size,
                             int bold, int serif) {
    if (!text || !len) return 0;
    CTLineRef line = br_line_for(text, len, size, bold, serif,
                                 br_color("ink"), NULL, NULL);
    if (!line) return 0;
    double width = CTLineGetTypographicBounds(line, NULL, NULL, NULL);
    CFRelease(line);
    return (float)width;
}

static float br_text(BrCanvas *c, float x, float y, float size, int bold,
                     int serif, const char *tone, const char *text,
                     size_t len) {
    if (!text || !len) return 0;
    CGColorRef color = br_color(tone ? tone : "ink");
    float ascent = 0, descent = 0;
    CTLineRef line = br_line_for(text, len, size, bold, serif, color,
                                 &ascent, &descent);
    if (!line) return 0;
    CGContextSetTextPosition(c->cg, x, c->h - y - ascent);
    CTLineDraw(line, c->cg);
    double width = CTLineGetTypographicBounds(line, NULL, NULL, NULL);
    CFRelease(line);
    return (float)width;
}

static int br_wrap(const char *text, size_t len, float size, int bold,
                   int serif, float max_width, BrSlice *out, int cap) {
    if (!text) return 0;
    int lines = 0;
    size_t start = 0;
    size_t i = 0;
    size_t last_space = (size_t)-1;
    while (i < len && lines < cap) {
        size_t step = i;
        uint32_t cp = 0;
        if (!utf8_decode((const unsigned char *)text, len, &step, &cp)) step = i + 1;
        float width = br_measure_text(text + start, step - start, size, bold,
                                      serif);
        if (width > max_width && step > start) {
            size_t cut = last_space != (size_t)-1 && last_space > start
                             ? last_space
                             : i;
            if (cut <= start) cut = i;
            out[lines].start = text + start;
            out[lines].len = cut - start;
            lines++;
            start = cut;
            while (start < len && text[start] == ' ') start++;
            last_space = (size_t)-1;
            i = start;
            continue;
        }
        if (cp == ' ') last_space = step;
        i = step;
    }
    if (start < len && lines < cap) {
        out[lines].start = text + start;
        out[lines].len = len - start;
        lines++;
    }
    return lines;
}

/* ---------------------------------------------------------------- nodes */

static Value *br_node_field(Value *node, size_t index) {
    if (!node || (node->kind != V_TUPLE && node->kind != V_LIST)) return NULL;
    if (node->as.sequence.count <= index) return NULL;
    return node->as.sequence.items[index];
}

static const char *br_node_tag(Value *node, size_t *len) {
    if (!node || (node->kind != V_TUPLE && node->kind != V_LIST)) return NULL;
    Value *tag = br_node_field(node, 0);
    if (!tag || tag->kind != V_STR) return NULL;
    if (len) *len = tag->as.string.len;
    return tag->as.string.data;
}

static const char *br_text_of(BrCanvas *c, Value *v, size_t *len) {
    if (!v) { if (len) *len = 0; return ""; }
    if (v->kind == V_STR) {
        if (len) *len = v->as.string.len;
        return v->as.string.data;
    }
    Buf tmp;
    buf_init(&tmp);
    display_value(&tmp, v, 1);
    char *copy = arena_strndup(c->arena, tmp.data ? tmp.data : "", tmp.len);
    if (len) *len = tmp.len;
    buf_free(&tmp);
    return copy;
}

static const char *br_tone_of(BrCanvas *c, Value *v, const char *fallback) {
    (void)c;
    if (!v || v->kind != V_STR) return fallback;
    return v->as.string.data;
}

static Value *br_children(Value *node, size_t index) {
    Value *v = br_node_field(node, index);
    if (v && v->kind == V_LIST) return v;
    return NULL;
}

static float br_child_height(BrCanvas *c, Value *node, float width);

static float br_list_height(BrCanvas *c, Value *list, float width, float gap) {
    if (!list) return 0;
    float total = 0;
    for (size_t i = 0; i < list->as.sequence.count; i++) {
        if (i) total += gap;
        total += br_child_height(c, list->as.sequence.items[i], width);
    }
    return total;
}

static float br_page_height(BrCanvas *c, Value *node, float width) {
    Value *sub = br_node_field(node, 2);
    size_t sub_len = 0;
    const char *sub_text = br_text_of(c, sub, &sub_len);
    float head = 38;
    if (sub_text && sub_len) head += 26;
    return head + 18 + br_list_height(c, br_children(node, 3), width, 16);
}

static float br_measure_node(BrCanvas *c, Value *node, float width) {
    size_t tag_len = 0;
    const char *tag = br_node_tag(node, &tag_len);
    if (!tag) return 0;
    if (tag_len == strlen("頁") && memcmp(tag, "頁", tag_len) == 0) {
        return br_page_height(c, node, width);
    }
    if (tag_len == strlen("題") && memcmp(tag, "題", tag_len) == 0) return 40;
    if (tag_len == strlen("副") && memcmp(tag, "副", tag_len) == 0) return 26;
    if (tag_len == strlen("文") && memcmp(tag, "文", tag_len) == 0) {
        Value *text = br_node_field(node, 1);
        size_t tl = 0;
        const char *t = br_text_of(c, text, &tl);
        BrSlice lines[128];
        int n = br_wrap(t, tl, 13.5f, 0, 0, width, lines, 128);
        return (n ? n : 1) * 21.0f;
    }
    if (tag_len == strlen("小") && memcmp(tag, "小", tag_len) == 0) {
        Value *text = br_node_field(node, 1);
        size_t tl = 0;
        const char *t = br_text_of(c, text, &tl);
        BrSlice lines[128];
        int n = br_wrap(t, tl, 11.5f, 0, 0, width, lines, 128);
        return (n ? n : 1) * 18.0f;
    }
    if (tag_len == strlen("縦") && memcmp(tag, "縦", tag_len) == 0) {
        return br_list_height(c, br_children(node, 1), width, 12);
    }
    if (tag_len == strlen("横") && memcmp(tag, "横", tag_len) == 0) {
        Value *list = br_children(node, 1);
        if (!list || !list->as.sequence.count) return 0;
        float gap = 12;
        float cw = (width - gap * (list->as.sequence.count - 1)) /
                   list->as.sequence.count;
        float tallest = 0;
        for (size_t i = 0; i < list->as.sequence.count; i++) {
            float h = br_child_height(c, list->as.sequence.items[i], cw);
            if (h > tallest) tallest = h;
        }
        return tallest;
    }
    if (tag_len == strlen("枠") && memcmp(tag, "枠", tag_len) == 0) {
        float inner = width - 36;
        float head = 0;
        Value *title = br_node_field(node, 1);
        size_t tl = 0;
        const char *t = br_text_of(c, title, &tl);
        if (t && tl) head = 26;
        return 18 + head + (head ? 10 : 0) +
               br_list_height(c, br_children(node, 2), inner, 12) + 18;
    }
    if (tag_len == strlen("指標") && memcmp(tag, "指標", tag_len) == 0) return 112;
    if (tag_len == strlen("表") && memcmp(tag, "表", tag_len) == 0) {
        Value *rows = br_node_field(node, 2);
        int n = (rows && (rows->kind == V_LIST || rows->kind == V_TUPLE))
                    ? (int)rows->as.sequence.count
                    : 0;
        return 16 + 32 + n * 36 + 16;
    }
    if ((tag_len == strlen("棒") && memcmp(tag, "棒", tag_len) == 0) ||
        (tag_len == strlen("折") && memcmp(tag, "折", tag_len) == 0)) {
        return 214;
    }
    if (tag_len == strlen("環") && memcmp(tag, "環", tag_len) == 0) return 210;
    if (tag_len == strlen("進") && memcmp(tag, "進", tag_len) == 0) return 58;
    if (tag_len == strlen("釦") && memcmp(tag, "釦", tag_len) == 0) return 40;
    if (tag_len == strlen("区") && memcmp(tag, "区", tag_len) == 0) {
        return (float)value_int_or(br_node_field(node, 1), 10);
    }
    if (tag_len == strlen("標") && memcmp(tag, "標", tag_len) == 0) return 34;
    if (tag_len == strlen("貼") && memcmp(tag, "貼", tag_len) == 0) return 26;
    return 0;
}

static float br_child_height(BrCanvas *c, Value *node, float width) {
    return br_measure_node(c, node, width);
}

/* ---------------------------------------------------------------- drawing */

static CGColorRef br_tone_color(const char *tone) {
    if (!tone) return br_color("ink");
    if (tone[0] == '#') return br_color(tone);
    if (strcmp(tone, "accent") == 0) return br_color("accent");
    if (strcmp(tone, "sage") == 0) return br_color("sage");
    if (strcmp(tone, "gold") == 0) return br_color("gold");
    if (strcmp(tone, "rose") == 0) return br_color("rose");
    if (strcmp(tone, "sky") == 0) return br_color("sky");
    if (strcmp(tone, "muted") == 0) return br_color("muted");
    if (strcmp(tone, "faint") == 0) return br_color("faint");
    if (strcmp(tone, "cream") == 0) return br_color("cream");
    if (strcmp(tone, "plum") == 0) return br_color("plum");
    return br_color("ink");
}

static CGColorRef br_tone_soft(const char *tone) {
    if (!tone) return br_color("accentSoft");
    if (tone[0] == '#') return br_color(tone);
    if (strcmp(tone, "accent") == 0) return br_color("accentSoft");
    if (strcmp(tone, "sage") == 0) return br_color("sageSoft");
    if (strcmp(tone, "gold") == 0) return br_color("goldSoft");
    if (strcmp(tone, "rose") == 0) return br_color("roseSoft");
    if (strcmp(tone, "sky") == 0) return br_color("skySoft");
    if (strcmp(tone, "plum") == 0) return br_color("plumSoft");
    return br_color("accentSoft");
}

static void br_draw_node(BrCanvas *c, Value *node, float x, float y,
                         float width);

static void br_draw_children(BrCanvas *c, Value *list, float x, float y,
                             float width, float gap) {
    if (!list) return;
    for (size_t i = 0; i < list->as.sequence.count; i++) {
        Value *child = list->as.sequence.items[i];
        br_draw_node(c, child, x, y, width);
        y += br_child_height(c, child, width) + gap;
    }
}

static void br_draw_page(BrCanvas *c, Value *node, float x, float y,
                         float width) {
    Value *title = br_node_field(node, 1);
    Value *sub = br_node_field(node, 2);
    size_t tl = 0, sl = 0;
    const char *t = br_text_of(c, title, &tl);
    const char *s = br_text_of(c, sub, &sl);
    float yy = y;
    if (t && tl) {
        br_text(c, x, yy + 2, 30.0f, 0, 1, "ink", t, tl);
        yy += 40;
    }
    if (s && sl) {
        br_text(c, x, yy + 4, 12.5f, 0, 0, "muted", s, sl);
        yy += 26;
    }
    yy += 16;
    br_draw_children(c, br_children(node, 3), x, yy, width, 16);
}

static void br_draw_card(BrCanvas *c, Value *node, float x, float y,
                         float width) {
    float height = br_measure_node(c, node, width);
    br_shadow(c, 12, 0.055f);
    br_round_fill(c, x, y, width, height, 16, br_color("card"));
    br_no_shadow(c);
    br_round_stroke(c, x, y, width, height, 16, br_color("line"), 1);
    float inner_x = x + 18;
    float inner_w = width - 36;
    float yy = y + 18;
    Value *title = br_node_field(node, 1);
    size_t tl = 0;
    const char *t = br_text_of(c, title, &tl);
    if (t && tl) {
        br_text(c, inner_x, yy, 15.0f, 1, 0, "ink", t, tl);
        br_line(c, inner_x, yy + 24, inner_x + inner_w, yy + 24,
                br_color("line"), 1);
        yy += 36;
    }
    br_draw_children(c, br_children(node, 2), inner_x, yy, inner_w, 12);
}

static void br_draw_metric(BrCanvas *c, Value *node, float x, float y,
                           float width) {
    const char *tone = br_tone_of(c, br_node_field(node, 5), "accent");
    br_shadow(c, 12, 0.05f);
    br_round_fill(c, x, y, width, 112, 16, br_color("card"));
    br_no_shadow(c);
    br_round_stroke(c, x, y, width, 112, 16, br_color("line"), 1);
    br_round_fill(c, x, y + 18, 4, 76, 2, br_tone_color(tone));
    size_t l1 = 0, l2 = 0, l3 = 0, l4 = 0;
    const char *label = br_text_of(c, br_node_field(node, 1), &l1);
    const char *value = br_text_of(c, br_node_field(node, 2), &l2);
    const char *unit = br_text_of(c, br_node_field(node, 3), &l3);
    const char *note = br_text_of(c, br_node_field(node, 4), &l4);
    br_text(c, x + 20, y + 18, 11.5f, 0, 0, "muted", label, l1);
    float vw = br_text(c, x + 20, y + 38, 30.0f, 1, 1, "ink", value, l2);
    if (unit && l3) {
        br_text(c, x + 24 + vw, y + 56, 11.5f, 0, 0, "muted", unit, l3);
    }
    br_text(c, x + 20, y + 84, 10.5f, 0, 0, tone, note, l4);
}

static void br_draw_table(BrCanvas *c, Value *node, float x, float y,
                          float width) {
    Value *cols = br_node_field(node, 1);
    Value *rows = br_node_field(node, 2);
    size_t ncols = cols && (cols->kind == V_LIST || cols->kind == V_TUPLE)
                       ? cols->as.sequence.count
                       : 0;
    size_t nrows = rows && (rows->kind == V_LIST || rows->kind == V_TUPLE)
                       ? rows->as.sequence.count
                       : 0;
    float height = br_measure_node(c, node, width);
    br_shadow(c, 12, 0.05f);
    br_round_fill(c, x, y, width, height, 16, br_color("card"));
    br_no_shadow(c);
    br_round_stroke(c, x, y, width, height, 16, br_color("line"), 1);
    if (!ncols) return;
    float pad = 16;
    float colw = (width - pad * 2) / (float)ncols;
    float yy = y + 14;
    br_fill_color(c, br_color("paper"));
    CGContextFillRect(c->cg, br_rect(c, x, yy, width, 32));
    for (size_t i = 0; i < ncols; i++) {
        size_t cl = 0;
        const char *ct = br_text_of(c, cols->as.sequence.items[i], &cl);
        br_clip(c, x + pad + i * colw, yy, colw - 8, 32);
        br_text(c, x + pad + i * colw, yy + 9, 10.5f, 1, 0, "muted", ct, cl);
        br_unclip(c);
    }
    yy += 32;
    for (size_t r = 0; r < nrows; r++) {
        Value *row = rows->as.sequence.items[r];
        if (r % 2 == 1) {
            br_fill_color(c, br_alpha(br_color("paper"), 0.55));
            CGContextFillRect(c->cg, br_rect(c, x, yy, width, 36));
        }
        for (size_t i = 0; i < ncols; i++) {
            size_t vl = 0;
            Value *cell = (row->kind == V_LIST || row->kind == V_TUPLE) &&
                                  i < row->as.sequence.count
                              ? row->as.sequence.items[i]
                              : NULL;
            const char *vt = br_text_of(c, cell, &vl);
            br_clip(c, x + pad + i * colw, yy, colw - 8, 36);
            br_text(c, x + pad + i * colw, yy + 10, 12.0f, 0, 0,
                    i == 0 ? "ink" : "muted", vt, vl);
            br_unclip(c);
        }
        yy += 36;
        br_line(c, x + pad, yy, x + width - pad, yy, br_color("line"), 0.6f);
    }
}

static void br_draw_bar(BrCanvas *c, Value *node, float x, float y,
                        float width) {
    Value *labels = br_node_field(node, 1);
    Value *values = br_node_field(node, 2);
    size_t n = values && values->kind == V_LIST ? values->as.sequence.count : 0;
    if (!n) return;
    float top = y + 20;
    float bottom = y + 178;
    float left = x + 6;
    float right = x + width - 6;
    float maxv = 0;
    for (size_t i = 0; i < n; i++) {
        double v = value_num_or(values->as.sequence.items[i], 0);
        if (v > maxv) maxv = v;
    }
    if (maxv <= 0) maxv = 1;
    for (int g = 0; g <= 3; g++) {
        float gy = bottom - (bottom - top) * g / 3.0f;
        br_line(c, left, gy, right, gy, br_color("line"), 0.7f);
    }
    float slot = (right - left) / (float)n;
    float barw = slot * 0.48f;
    if (barw > 34) barw = 34;
    for (size_t i = 0; i < n; i++) {
        double v = value_num_or(values->as.sequence.items[i], 0);
        float bh = (float)((bottom - top) * v / maxv);
        float bx = left + slot * i + (slot - barw) / 2;
        br_round_fill(c, bx, bottom - bh, barw, bh, 5,
                      br_alpha(br_color("accent"), i + 1 == n ? 1.0 : 0.55));
        if (labels && i < labels->as.sequence.count) {
            size_t ll = 0;
            const char *lt = br_text_of(c, labels->as.sequence.items[i], &ll);
            float tw = br_measure_text(lt, ll, 9.5f, 0, 0);
            br_text(c, bx + (barw - tw) / 2, bottom + 9, 9.5f, 0, 0, "muted",
                    lt, ll);
        }
    }
}

static void br_draw_line_chart(BrCanvas *c, Value *node, float x, float y,
                               float width) {
    Value *labels = br_node_field(node, 1);
    Value *values = br_node_field(node, 2);
    size_t n = values && values->kind == V_LIST ? values->as.sequence.count : 0;
    if (!n) return;
    float top = y + 22;
    float bottom = y + 172;
    float left = x + 8;
    float right = x + width - 8;
    double maxv = 0, minv = 1e18;
    for (size_t i = 0; i < n; i++) {
        double v = value_num_or(values->as.sequence.items[i], 0);
        if (v > maxv) maxv = v;
        if (v < minv) minv = v;
    }
    double span = maxv - minv;
    if (span < 0.8) span = 0.8;
    maxv += span * 0.22;
    minv -= span * 0.22;
    for (int g = 0; g <= 3; g++) {
        float gy = bottom - (bottom - top) * g / 3.0f;
        br_line(c, left, gy, right, gy, br_color("line"), 0.7f);
    }
    float dx = n > 1 ? (right - left) / (float)(n - 1) : 0;
    CGPoint pts[256];
    if (n > 256) n = 256;
    for (size_t i = 0; i < n; i++) {
        double v = value_num_or(values->as.sequence.items[i], 0);
        float px = left + dx * i;
        float py = bottom - (float)((bottom - top) * (v - minv) / (maxv - minv));
        pts[i] = CGPointMake(px, c->h - py);
    }
    CGColorRef fill = br_alpha(br_color("accent"), 0.10);
    CGContextMoveToPoint(c->cg, pts[0].x, c->h - bottom);
    for (size_t i = 0; i < n; i++) CGContextAddLineToPoint(c->cg, pts[i].x, pts[i].y);
    CGContextAddLineToPoint(c->cg, pts[n - 1].x, c->h - bottom);
    CGContextClosePath(c->cg);
    br_fill_color(c, fill);
    CGContextFillPath(c->cg);
    CGColorRelease(fill);
    br_stroke_color(c, br_color("accent"), 2.2f);
    CGContextSetLineJoin(c->cg, kCGLineJoinRound);
    CGContextSetLineCap(c->cg, kCGLineCapRound);
    CGContextMoveToPoint(c->cg, pts[0].x, pts[0].y);
    for (size_t i = 1; i < n; i++) CGContextAddLineToPoint(c->cg, pts[i].x, pts[i].y);
    CGContextStrokePath(c->cg);
    for (size_t i = 0; i < n; i++) {
        br_circle(c, pts[i].x, c->h - pts[i].y, 3.2f, br_color("card"), 1);
        br_circle(c, pts[i].x, c->h - pts[i].y, 3.2f, br_color("accent"), 0);
    }
    if (labels) {
        for (size_t i = 0; i < n && i < labels->as.sequence.count; i++) {
            size_t ll = 0;
            const char *lt = br_text_of(c, labels->as.sequence.items[i], &ll);
            float tw = br_measure_text(lt, ll, 9.0f, 0, 0);
            br_text(c, pts[i].x - tw / 2, bottom + 9, 9.0f, 0, 0, "muted", lt, ll);
        }
    }
}

static void br_draw_ring(BrCanvas *c, Value *node, float x, float y,
                         float width) {
    double value = value_num_or(br_node_field(node, 1), 0);
    double max = value_num_or(br_node_field(node, 2), 100);
    size_t cl = 0;
    const char *center = br_text_of(c, br_node_field(node, 3), &cl);
    if (max <= 0) max = 100;
    float cx = x + width / 2;
    float cy = y + 100;
    float radius = 66;
    CGContextSetLineWidth(c->cg, 14);
    CGContextSetLineCap(c->cg, kCGLineCapRound);
    br_stroke_color(c, br_color("line"), 14);
    CGContextAddArc(c->cg, cx, c->h - cy, radius, 0, (CGFloat)M_PI * 2, 0);
    CGContextStrokePath(c->cg);
    CGFloat start = (CGFloat)M_PI / 2;
    CGFloat end = start - (CGFloat)(M_PI * 2 * (value / max));
    br_stroke_color(c, br_color("accent"), 14);
    CGContextAddArc(c->cg, cx, c->h - cy, radius, start, end, 1);
    CGContextStrokePath(c->cg);
    float tw = br_measure_text(center, cl, 30.0f, 1, 1);
    br_text(c, cx - tw / 2, cy - 20, 30.0f, 1, 1, "ink", center, cl);
    float lw = br_measure_text("健康分", strlen("健康分"), 10.0f, 0, 0);
    br_text(c, cx - lw / 2, cy + 22, 10.0f, 0, 0, "muted", "健康分",
            strlen("健康分"));
}

static void br_draw_progress(BrCanvas *c, Value *node, float x, float y,
                             float width) {
    size_t ll = 0;
    const char *label = br_text_of(c, br_node_field(node, 1), &ll);
    double value = value_num_or(br_node_field(node, 2), 0);
    double max = value_num_or(br_node_field(node, 3), 100);
    if (max <= 0) max = 100;
    br_text(c, x, y, 12.0f, 0, 0, "ink", label, ll);
    char pct[32];
    snprintf(pct, sizeof(pct), "%d%%", (int)(value * 100 / max));
    float pw = br_measure_text(pct, strlen(pct), 11.0f, 0, 0);
    br_text(c, x + width - pw, y, 11.0f, 0, 0, "muted", pct, strlen(pct));
    float by = y + 26;
    br_round_fill(c, x, by, width, 8, 4, br_color("line"));
    float fillw = (float)(width * value / max);
    if (fillw < 8) fillw = 8;
    if (fillw > width) fillw = width;
    br_round_fill(c, x, by, fillw, 8, 4, br_color("accent"));
}

static void br_draw_button(BrCanvas *c, Value *node, float x, float y,
                           float width) {
    size_t ll = 0;
    const char *label = br_text_of(c, br_node_field(node, 1), &ll);
    Value *command = br_node_field(node, 2);
    const char *tone = br_tone_of(c, br_node_field(node, 3), "accent");
    int filled = strcmp(tone, "ghost") != 0;
    if (filled) {
        br_round_fill(c, x, y, width, 40, 10, br_tone_color(tone));
    } else {
        br_round_fill(c, x, y, width, 40, 10, br_color("card"));
        br_round_stroke(c, x, y, width, 40, 10, br_color("line"), 1);
    }
    float tw = br_measure_text(label, ll, 12.0f, 1, 0);
    br_text(c, x + (width - tw) / 2, y + 12, 12.0f, 1, 0,
            filled ? "cream" : "ink", label, ll);
    br_hit(c, x, y, width, 40, command, 0);
}

static void br_draw_badge(BrCanvas *c, Value *node, float x, float y,
                          float width) {
    (void)width;
    size_t tl = 0;
    const char *text = br_text_of(c, br_node_field(node, 1), &tl);
    const char *tone = br_tone_of(c, br_node_field(node, 2), "accent");
    float tw = br_measure_text(text, tl, 10.0f, 1, 0);
    br_round_fill(c, x, y, tw + 18, 22, 11, br_tone_soft(tone));
    br_text(c, x + 9, y + 5, 10.0f, 1, 0, tone, text, tl);
}

static void br_draw_kv(BrCanvas *c, Value *node, float x, float y,
                       float width) {
    size_t ll = 0, vl = 0;
    const char *label = br_text_of(c, br_node_field(node, 1), &ll);
    const char *value = br_text_of(c, br_node_field(node, 2), &vl);
    br_text(c, x, y + 7, 11.5f, 0, 0, "muted", label, ll);
    float vw = br_measure_text(value, vl, 12.0f, 0, 0);
    br_text(c, x + width - vw, y + 7, 12.0f, 0, 0, "ink", value, vl);
}

static void br_draw_node(BrCanvas *c, Value *node, float x, float y,
                         float width) {
    size_t tag_len = 0;
    const char *tag = br_node_tag(node, &tag_len);
    if (!tag) return;
    if (tag_len == strlen("頁") && memcmp(tag, "頁", tag_len) == 0) {
        br_draw_page(c, node, x, y, width);
    } else if (tag_len == strlen("題") && memcmp(tag, "題", tag_len) == 0) {
        size_t tl = 0;
        const char *t = br_text_of(c, br_node_field(node, 1), &tl);
        br_text(c, x, y + 6, 19.0f, 1, 1, "ink", t, tl);
    } else if (tag_len == strlen("副") && memcmp(tag, "副", tag_len) == 0) {
        size_t tl = 0;
        const char *t = br_text_of(c, br_node_field(node, 1), &tl);
        br_text(c, x, y + 4, 13.5f, 0, 0, "muted", t, tl);
    } else if (tag_len == strlen("文") && memcmp(tag, "文", tag_len) == 0) {
        size_t tl = 0;
        const char *t = br_text_of(c, br_node_field(node, 1), &tl);
        const char *tone = br_tone_of(c, br_node_field(node, 2), "muted");
        BrSlice lines[128];
        int n = br_wrap(t, tl, 13.5f, 0, 0, width, lines, 128);
        for (int i = 0; i < n; i++) {
            br_text(c, x, y + i * 21.0f, 13.5f, 0, 0, tone,
                    lines[i].start, lines[i].len);
        }
    } else if (tag_len == strlen("小") && memcmp(tag, "小", tag_len) == 0) {
        size_t tl = 0;
        const char *t = br_text_of(c, br_node_field(node, 1), &tl);
        const char *tone = br_tone_of(c, br_node_field(node, 2), "faint");
        BrSlice lines[128];
        int n = br_wrap(t, tl, 11.5f, 0, 0, width, lines, 128);
        for (int i = 0; i < n; i++) {
            br_text(c, x, y + i * 18.0f, 11.5f, 0, 0, tone,
                    lines[i].start, lines[i].len);
        }
    } else if (tag_len == strlen("縦") && memcmp(tag, "縦", tag_len) == 0) {
        br_draw_children(c, br_children(node, 1), x, y, width, 12);
    } else if (tag_len == strlen("横") && memcmp(tag, "横", tag_len) == 0) {
        Value *list = br_children(node, 1);
        if (!list || !list->as.sequence.count) return;
        float gap = 12;
        float cw = (width - gap * (list->as.sequence.count - 1)) /
                   list->as.sequence.count;
        for (size_t i = 0; i < list->as.sequence.count; i++) {
            br_draw_node(c, list->as.sequence.items[i], x + i * (cw + gap), y, cw);
        }
    } else if (tag_len == strlen("枠") && memcmp(tag, "枠", tag_len) == 0) {
        br_draw_card(c, node, x, y, width);
    } else if (tag_len == strlen("指標") && memcmp(tag, "指標", tag_len) == 0) {
        br_draw_metric(c, node, x, y, width);
    } else if (tag_len == strlen("表") && memcmp(tag, "表", tag_len) == 0) {
        br_draw_table(c, node, x, y, width);
    } else if (tag_len == strlen("棒") && memcmp(tag, "棒", tag_len) == 0) {
        br_draw_bar(c, node, x, y, width);
    } else if (tag_len == strlen("折") && memcmp(tag, "折", tag_len) == 0) {
        br_draw_line_chart(c, node, x, y, width);
    } else if (tag_len == strlen("環") && memcmp(tag, "環", tag_len) == 0) {
        br_draw_ring(c, node, x, y, width);
    } else if (tag_len == strlen("進") && memcmp(tag, "進", tag_len) == 0) {
        br_draw_progress(c, node, x, y, width);
    } else if (tag_len == strlen("釦") && memcmp(tag, "釦", tag_len) == 0) {
        br_draw_button(c, node, x, y, width);
    } else if (tag_len == strlen("区") && memcmp(tag, "区", tag_len) == 0) {
        return;
    } else if (tag_len == strlen("標") && memcmp(tag, "標", tag_len) == 0) {
        br_draw_kv(c, node, x, y, width);
    } else if (tag_len == strlen("貼") && memcmp(tag, "貼", tag_len) == 0) {
        br_draw_badge(c, node, x, y, width);
    }
}

/* ---------------------------------------------------------------- app */

typedef struct {
    Arena arena;
    Env *env;
    Value *state;
    Value *scene;
    Value *menu;
    Value *title;
    Value *subtitle;
    int page;
    float scroll;
    float content_height;
    int width, height;
    char path[1024];
    char error[1024];
    int input_open;
    char input_key[96];
    char input_label[160];
    char input_buf[512];
    size_t input_len;
    BrHit *last_hits;
    size_t last_hit_count;
    size_t last_hit_cap;
} BrApp;

static char *br_read_all(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    Buf b;
    buf_init(&b);
    char chunk[8192];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) buf_put(&b, chunk, n);
    fclose(f);
    if (!b.data) buf_put(&b, "", 0);
    *out_len = b.len;
    return buf_steal(&b);
}

static Value *br_make_cmd(BrApp *app, const char *tag, long n) {
    Value *items[2];
    items[0] = value_string_n(&app->arena, tag, strlen(tag));
    items[1] = value_int(&app->arena, n);
    return value_list(&app->arena, items, 2);
}

static int br_sync_scene(BrApp *app, Value **out_node) {
    *out_node = NULL;
    if (!app->scene) {
        snprintf(app->error, sizeof(app->error), "没有可渲染的場面");
        return 0;
    }
    Buf sink;
    buf_init(&sink);
    EmberError err = {0};
    EvalCtx ctx = {0};
    ctx.arena = &app->arena;
    ctx.out = &sink;
    ctx.call_depth = 0;
    Value *result = apply_value(app->scene, app->state, 0, &ctx, &err);
    buf_free(&sink);
    if (!result) {
        snprintf(app->error, sizeof(app->error), "%s", err.msg);
        return 0;
    }
    Value *page = br_node_field(result, 0);
    Value *node = br_node_field(result, 1);
    if (!page || page->kind != V_INT || !node) {
        snprintf(app->error, sizeof(app->error),
                 "場面必须返回 (页号, 界面樹)");
        return 0;
    }
    app->page = (int)page->as.integer;
    app->error[0] = '\0';
    *out_node = node;
    return 1;
}

static int br_app_init(BrApp *app, const char *path) {
    memset(app, 0, sizeof(*app));
    snprintf(app->path, sizeof(app->path), "%s", path);
    arena_init(&app->arena);
    size_t len = 0;
    char *source = br_read_all(path, &len);
    if (!source) {
        snprintf(app->error, sizeof(app->error), "cannot read `%s`", path);
        return 0;
    }
    Buf sink;
    buf_init(&sink);
    EmberError err = {0};
    bool ok = run_source(&app->arena, source, len, &sink, &err);
    buf_free(&sink);
    free(source);
    if (!ok) {
        snprintf(app->error, sizeof(app->error), "line %d: %s", err.line,
                 err.msg);
        return 0;
    }
    app->env = g_source_env;
    const char *scene_name = g_scene_name ? g_scene_name : "画面";
    app->scene = env_lookup(app->env, scene_name);
    app->state = env_lookup(app->env, "初期");
    if (!app->state) app->state = value_unit(&app->arena);
    app->menu = env_lookup(app->env, "メニュー");
    app->title = env_lookup(app->env, "題名");
    app->subtitle = env_lookup(app->env, "副題");
    if (!app->scene) {
        snprintf(app->error, sizeof(app->error),
                 "`%s` 未用 `場面` 声明", scene_name);
        return 0;
    }
    Value *node = NULL;
    if (!br_sync_scene(app, &node)) return 0;
    return 1;
}

static void br_dispatch(BrApp *app, Value *command) {
    if (!command) return;
    size_t tag_len = 0;
    const char *tag = br_node_tag(command, &tag_len);
    if (tag && tag_len == strlen("入力") && memcmp(tag, "入力", tag_len) == 0) {
        Value *key = br_node_field(command, 1);
        Value *label = br_node_field(command, 2);
        if (key && key->kind == V_STR) {
            snprintf(app->input_key, sizeof(app->input_key), "%s",
                     key->as.string.data);
        } else {
            app->input_key[0] = '\0';
        }
        if (label && label->kind == V_STR) {
            snprintf(app->input_label, sizeof(app->input_label), "%s",
                     label->as.string.data);
        } else {
            snprintf(app->input_label, sizeof(app->input_label), "输入");
        }
        app->input_open = 1;
        app->input_len = 0;
        app->input_buf[0] = '\0';
        return;
    }
    if (tag && tag_len == strlen("頁") && memcmp(tag, "頁", tag_len) == 0) {
        app->scroll = 0;
    }
    Value *op = env_lookup(app->env, "操作");
    if (!op) return;
    Buf sink;
    buf_init(&sink);
    EmberError err = {0};
    EvalCtx ctx = {0};
    ctx.arena = &app->arena;
    ctx.out = &sink;
    ctx.call_depth = 0;
    Value *next = apply_value(op, app->state, 0, &ctx, &err);
    if (!next) {
        snprintf(app->error, sizeof(app->error), "%s", err.msg);
        buf_free(&sink);
        return;
    }
    next = apply_value(next, command, 0, &ctx, &err);
    if (!next) {
        snprintf(app->error, sizeof(app->error), "%s", err.msg);
        buf_free(&sink);
        return;
    }
    buf_free(&sink);
    if (next->kind != V_UNIT) app->state = next;
    app->error[0] = '\0';
}

static void br_submit_input(BrApp *app) {
    Value *items[3];
    items[0] = value_string_n(&app->arena, "入力完了", strlen("入力完了"));
    items[1] = value_string_n(&app->arena, app->input_key,
                              strlen(app->input_key));
    items[2] = value_string_n(&app->arena, app->input_buf, app->input_len);
    Value *command = value_list(&app->arena, items, 3);
    app->input_open = 0;
    br_dispatch(app, command);
}

/* ---------------------------------------------------------------- chrome */

static void br_menu_item(BrCanvas *c, BrApp *app, Value *item, float x,
                         float y, float w, int index, int active) {
    Value *label = br_node_field(item, 0);
    Value *pagev = br_node_field(item, 1);
    int page = pagev && pagev->kind == V_INT ? (int)pagev->as.integer : index;
    size_t ll = 0;
    const char *text = br_text_of(c, label, &ll);
    if (active) {
        CGColorRef fill = br_alpha(br_color("cream"), 0.10);
        br_round_fill(c, x, y, w, 28, 8, fill);
        CGColorRelease(fill);
        br_round_fill(c, x, y + 6, 3, 16, 1.5, br_color("accent"));
    }
    char num[8];
    snprintf(num, sizeof(num), "%02d", (int)index + 1);
    br_text(c, x + 14, y + 7, 9.0f, 1, 0,
            active ? "accent" : "faint", num, strlen(num));
    br_clip(c, x + 40, y, w - 46, 28);
    br_text(c, x + 40, y + 5, 12.0f, active ? 1 : 0, 0,
            active ? "cream" : "cream", text, ll);
    br_unclip(c);
    br_hit(c, x, y, w, 28, br_make_cmd(app, "頁", page), 1);
}

static void br_draw_sidebar(BrCanvas *c, BrApp *app) {
    br_rect_fill(c, 0, BR_TOPBAR, BR_SIDEBAR, c->h - BR_TOPBAR,
                 br_color("sidebar"));
    br_line(c, BR_SIDEBAR - 1, BR_TOPBAR, BR_SIDEBAR - 1, c->h - BR_STATUS,
            br_alpha(br_color("cream"), 0.08), 1);
    /* brand */
    br_round_fill(c, 22, BR_TOPBAR + 20, 44, 44, 22, br_color("accent"));
    br_text(c, 34, BR_TOPBAR + 29, 21.0f, 1, 1, "cream", "犬", strlen("犬"));
    const char *title = app->title && app->title->kind == V_STR
                            ? app->title->as.string.data
                            : "狗狗生活健康助手系统";
    br_clip(c, 78, BR_TOPBAR + 20, BR_SIDEBAR - 92, 26);
    br_text(c, 78, BR_TOPBAR + 24, 13.0f, 1, 0, "cream", title, strlen(title));
    br_unclip(c);
    const char *sub = app->subtitle && app->subtitle->kind == V_STR
                          ? app->subtitle->as.string.data
                          : "本机照护工作台";
    br_text(c, 78, BR_TOPBAR + 45, 9.5f, 0, 0, "faint", sub, strlen(sub));

    float menu_y = BR_TOPBAR + 86;
    if (app->menu && app->menu->kind == V_LIST) {
        size_t n = app->menu->as.sequence.count;
        for (size_t i = 0; i < n; i++) {
            if (menu_y + 28 > c->h - BR_STATUS - 34) break;
            Value *entry = app->menu->as.sequence.items[i];
            Value *pv = br_node_field(entry, 1);
            int pnum = pv && pv->kind == V_INT ? (int)pv->as.integer : (int)i;
            int active = app->page == pnum;
            br_menu_item(c, app, entry, 12, menu_y, BR_SIDEBAR - 24, (int)i,
                         active);
            menu_y += 29;
        }
    }
    br_text(c, 22, c->h - BR_STATUS - 22, 9.0f, 0, 0, "faint",
            "本机档案 · 无网络", strlen("本机档案 · 无网络"));
}

static void br_draw_topbar(BrCanvas *c, BrApp *app) {
    br_rect_fill(c, 0, 0, c->w, BR_TOPBAR, br_color("dark"));
    const char *title = app->title && app->title->kind == V_STR
                            ? app->title->as.string.data
                            : "Ember Browser";
    float tw = br_measure_text(title, strlen(title), 13.0f, 1, 0);
    br_text(c, (c->w - tw) / 2, 14, 13.0f, 1, 0, "cream", title,
            strlen(title));
}

static void br_draw_status(BrCanvas *c, BrApp *app) {
    float y = c->h - BR_STATUS;
    br_rect_fill(c, 0, y, c->w, BR_STATUS, br_color("cream"));
    br_line(c, 0, y, c->w, y, br_color("line"), 1);
    br_text(c, 14, y + 8, 9.0f, 1, 0, "muted",
            "EMBER BROWSER 1.0", strlen("EMBER BROWSER 1.0"));
    const char *hint = "纯自绘 · 0 网页文件";
    float hw = br_measure_text(hint, strlen(hint), 9.0f, 0, 0);
    br_text(c, c->w - hw - 24, y + 8, 9.0f, 0, 0, "muted", hint, strlen(hint));
    if (app->menu && app->menu->kind == V_LIST && app->page >= 0) {
        for (size_t i = 0; i < app->menu->as.sequence.count; i++) {
            Value *item = app->menu->as.sequence.items[i];
            Value *pv = br_node_field(item, 1);
            int pnum = pv && pv->kind == V_INT ? (int)pv->as.integer : (int)i;
            if (pnum != app->page) continue;
            Value *label = br_node_field(item, 0);
            if (label && label->kind == V_STR) {
                char mid[160];
                snprintf(mid, sizeof(mid), "当前 · %s", label->as.string.data);
                float mw = br_measure_text(mid, strlen(mid), 9.0f, 0, 0);
                br_text(c, (c->w - mw) / 2, y + 8, 9.0f, 0, 0, "muted", mid,
                        strlen(mid));
            }
            break;
        }
    }
}

static void br_draw_input(BrCanvas *c, BrApp *app) {
    CGColorRef dim = br_alpha(br_color("dark"), 0.32);
    br_rect_fill(c, 0, 0, c->w, c->h, dim);
    CGColorRelease(dim);
    float w = 460, h = 214;
    float x = (c->w - w) / 2, y = (c->h - h) / 2;
    br_shadow(c, 30, 0.20f);
    br_round_fill(c, x, y, w, h, 18, br_color("card"));
    br_no_shadow(c);
    br_text(c, x + 26, y + 24, 11.0f, 1, 0, "accent", "输入", strlen("输入"));
    br_text(c, x + 26, y + 44, 19.0f, 1, 1, "ink", app->input_label,
            strlen(app->input_label));
    br_round_fill(c, x + 26, y + 92, w - 52, 48, 10, br_color("paper"));
    br_round_stroke(c, x + 26, y + 92, w - 52, 48, 10, br_color("line"), 1);
    br_clip(c, x + 38, y + 96, w - 76, 40);
    br_text(c, x + 42, y + 104, 17.0f, 0, 0, "ink", app->input_buf,
            app->input_len);
    float typed = br_measure_text(app->input_buf, app->input_len, 17.0f, 0,
                                  0);
    br_rect_fill(c, x + 44 + typed, y + 103, 1.5f, 24, br_color("accent"));
    br_unclip(c);
    br_text(c, x + 26, y + 160, 9.5f, 0, 0, "faint",
            "回车确认 · Esc 取消 · 数字与文字均可", strlen("回车确认 · Esc 取消 · 数字与文字均可"));
}

static void br_draw_error(BrCanvas *c, BrApp *app) {
    if (!app->error[0]) return;
    float w = c->w - BR_SIDEBAR - 80;
    if (w > 640) w = 640;
    float x = BR_SIDEBAR + 40, y = 64;
    br_round_fill(c, x, y, w, 54, 12, br_color("roseSoft"));
    br_round_stroke(c, x, y, w, 54, 12, br_color("rose"), 1);
    br_text(c, x + 16, y + 12, 11.0f, 1, 0, "rose", app->error,
            strlen(app->error));
    br_text(c, x + 16, y + 32, 9.0f, 0, 0, "muted",
            "检查 .emb 源码后重新启动浏览器", strlen("检查 .emb 源码后重新启动浏览器"));
}

static void br_render(BrApp *app, CGContextRef cg, float w, float h) {
    free(app->last_hits);
    app->last_hits = NULL;
    app->last_hit_count = 0;
    app->last_hit_cap = 0;
    float viewport = h - BR_TOPBAR - BR_STATUS;
    if (app->content_height > viewport) {
        float max_scroll = app->content_height - viewport;
        if (app->scroll > max_scroll) app->scroll = max_scroll;
    } else {
        app->scroll = 0;
    }
    if (app->scroll < 0) app->scroll = 0;
    BrCanvas canvas = {0};
    BrCanvas *c = &canvas;
    c->cg = cg;
    c->arena = &app->arena;
    c->w = w;
    c->h = h;
    app->width = (int)w;
    app->height = (int)h;
    c->scroll = app->scroll;
    CGContextSetShouldAntialias(cg, true);
    CGContextSetAllowsAntialiasing(cg, true);
    CGContextSetInterpolationQuality(cg, kCGInterpolationHigh);

    br_rect_fill(c, 0, 0, w, h, br_color("bg"));

    Value *node = NULL;
    int ok = br_sync_scene(app, &node);

    br_draw_topbar(c, app);
    br_draw_sidebar(c, app);

    float cx = BR_SIDEBAR;
    float cy = BR_TOPBAR;
    float cw = w - BR_SIDEBAR;
    float ch = h - BR_TOPBAR - BR_STATUS;
    br_rect_fill(c, cx, cy, cw, ch, br_color("bg"));
    /* soft vertical wash, clipped to the stage so the sidebar stays clean */
    br_clip(c, cx, cy, cw, ch);
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGFloat colors[8] = {0.968f, 0.949f, 0.925f, 1.0f, 0.945f, 0.921f, 0.878f, 1.0f};
    CGFloat locs[2] = {0.0f, 1.0f};
    CGGradientRef grad = CGGradientCreateWithColorComponents(space, colors, locs, 2);
    CGContextDrawLinearGradient(cg, grad, CGPointMake(cx, c->h - cy), CGPointMake(cx, c->h - (cy + ch)), 0);
    CGGradientRelease(grad);
    CGColorSpaceRelease(space);
    br_unclip(c);

    br_clip(c, cx, cy, cw, ch);
    float inner_x = cx + 30;
    float inner_y = cy + 24 - app->scroll;
    float inner_w = cw - 60;
    if (ok && node) {
        float height = br_measure_node(c, node, inner_w);
        app->content_height = height + 24;
        br_draw_node(c, node, inner_x, inner_y, inner_w);
    } else {
        br_text(c, inner_x, inner_y + 10, 18.0f, 1, 1, "ink", "界面暂时无法渲染",
                strlen("界面暂时无法渲染"));
    }
    br_unclip(c);

    /* scrollbar */
    float view_h = ch;
    if (app->content_height > view_h + 1) {
        float track_x = w - 9;
        float track_y = cy + 10;
        float track_h = ch - 20;
        br_round_fill(c, track_x, track_y, 4, track_h, 2,
                      br_alpha(br_color("line"), 0.8));
        float ratio = view_h / app->content_height;
        float thumb_h = track_h * ratio;
        if (thumb_h < 30) thumb_h = 30;
        float max_scroll = app->content_height - view_h;
        float t = max_scroll > 0 ? app->scroll / max_scroll : 0;
        br_round_fill(c, track_x, track_y + (track_h - thumb_h) * t, 4, thumb_h,
                      2, br_color("faint"));
    }

    br_draw_status(c, app);
    br_draw_error(c, app);
    if (app->input_open) br_draw_input(c, app);

    app->scroll = c->scroll;

    app->last_hits = c->hits;
    app->last_hit_count = c->hit_count;
    app->last_hit_cap = c->hit_cap;
}

static int br_click(BrApp *app, float x, float y) {
    if (app->input_open) {
        float w = 460, h = 214;
        float bx = (app->width - w) / 2, by = (app->height - h) / 2;
        if (x < bx || x > bx + w || y < by || y > by + h) return 0;
        return 0;
    }
    for (size_t i = app->last_hit_count; i > 0; i--) {
        BrHit *hit = &app->last_hits[i - 1];
        if (x >= hit->x && x <= hit->x + hit->w && y >= hit->y &&
            y <= hit->y + hit->h) {
            br_dispatch(app, hit->command);
            return 1;
        }
    }
    return 0;
}

static void br_scroll(BrApp *app, float dy) {
    if (app->input_open) return;
    app->scroll += dy;
    float viewport = (float)app->height - BR_TOPBAR - BR_STATUS;
    if (app->content_height > viewport) {
        float max_scroll = app->content_height - viewport;
        if (app->scroll > max_scroll) app->scroll = max_scroll;
    } else {
        app->scroll = 0;
    }
    if (app->scroll < 0) app->scroll = 0;
}

static void br_insert_text(BrApp *app, const char *text) {
    if (!app->input_open || !text) return;
    size_t add = strlen(text);
    if (app->input_len + add >= sizeof(app->input_buf)) {
        add = sizeof(app->input_buf) - 1 - app->input_len;
    }
    memcpy(app->input_buf + app->input_len, text, add);
    app->input_len += add;
    app->input_buf[app->input_len] = '\0';
}

static void br_key(BrApp *app, const char *utf8) {
    if (app->input_open) {
        if (!utf8) return;
        unsigned char ch = (unsigned char)utf8[0];
        if (ch == 27) {
            app->input_open = 0;
        } else if (ch == 13 || ch == 10) {
            br_submit_input(app);
        } else if (ch == 127 || ch == 8) {
            while (app->input_len > 0) {
                app->input_len--;
                if (((unsigned char)app->input_buf[app->input_len] & 0xC0) !=
                    0x80) {
                    break;
                }
            }
            app->input_buf[app->input_len] = '\0';
        } else if (ch >= 32) {
            size_t add = strlen(utf8);
            if (app->input_len + add < sizeof(app->input_buf)) {
                memcpy(app->input_buf + app->input_len, utf8, add);
                app->input_len += add;
                app->input_buf[app->input_len] = '\0';
            }
        }
        return;
    }
    if (utf8 && utf8[0] == 27) {
        app->scroll = 0;
    }
}


/* ---------------------------------------------------------------- dump */

static void br_dump_text(Buf *out, Value *v) {
    if (!v) return;
    if (v->kind == V_STR) {
        buf_put(out, v->as.string.data, v->as.string.len);
    } else {
        display_value(out, v, 1);
    }
}

static void br_dump_node(Buf *out, Value *node, int indent, int width) {
    size_t tag_len = 0;
    const char *tag = br_node_tag(node, &tag_len);
    if (!tag) return;
    (void)width;
    for (int i = 0; i < indent; i++) buf_puts(out, "  ");
    if (tag_len == strlen("頁") && memcmp(tag, "頁", tag_len) == 0) {
        buf_puts(out, "# ");
        br_dump_text(out, br_node_field(node, 1));
        buf_puts(out, "\n");
        Value *sub = br_node_field(node, 2);
        if (sub && !(sub->kind == V_STR && sub->as.string.len == 0)) {
            for (int i = 0; i < indent; i++) buf_puts(out, "  ");
            buf_puts(out, "");
            br_dump_text(out, sub);
            buf_puts(out, "\n");
        }
        Value *children = br_children(node, 3);
        if (children) {
            for (size_t i = 0; i < children->as.sequence.count; i++) {
                br_dump_node(out, children->as.sequence.items[i], indent + 1,
                             width);
            }
        }
    } else if (tag_len == strlen("題") && memcmp(tag, "題", tag_len) == 0) {
        buf_puts(out, "## ");
        br_dump_text(out, br_node_field(node, 1));
        buf_puts(out, "\n");
    } else if (tag_len == strlen("副") && memcmp(tag, "副", tag_len) == 0) {
        br_dump_text(out, br_node_field(node, 1));
        buf_puts(out, "\n");
    } else if ((tag_len == strlen("文") && memcmp(tag, "文", tag_len) == 0) ||
               (tag_len == strlen("小") && memcmp(tag, "小", tag_len) == 0)) {
        br_dump_text(out, br_node_field(node, 1));
        buf_puts(out, "\n");
    } else if (tag_len == strlen("縦") && memcmp(tag, "縦", tag_len) == 0) {
        Value *children = br_children(node, 1);
        if (children) {
            for (size_t i = 0; i < children->as.sequence.count; i++) {
                br_dump_node(out, children->as.sequence.items[i], indent, width);
            }
        }
    } else if (tag_len == strlen("横") && memcmp(tag, "横", tag_len) == 0) {
        Value *children = br_children(node, 1);
        if (children) {
            for (size_t i = 0; i < children->as.sequence.count; i++) {
                br_dump_node(out, children->as.sequence.items[i], indent, width);
            }
        }
    } else if (tag_len == strlen("枠") && memcmp(tag, "枠", tag_len) == 0) {
        buf_puts(out, "[");
        br_dump_text(out, br_node_field(node, 1));
        buf_puts(out, "]\n");
        Value *children = br_children(node, 2);
        if (children) {
            for (size_t i = 0; i < children->as.sequence.count; i++) {
                br_dump_node(out, children->as.sequence.items[i], indent + 1,
                             width);
            }
        }
    } else if (tag_len == strlen("指標") && memcmp(tag, "指標", tag_len) == 0) {
        br_dump_text(out, br_node_field(node, 1));
        buf_puts(out, ": ");
        br_dump_text(out, br_node_field(node, 2));
        buf_puts(out, " ");
        br_dump_text(out, br_node_field(node, 3));
        buf_puts(out, " · ");
        br_dump_text(out, br_node_field(node, 4));
        buf_puts(out, "\n");
    } else if (tag_len == strlen("表") && memcmp(tag, "表", tag_len) == 0) {
        Value *cols = br_node_field(node, 1);
        Value *rows = br_node_field(node, 2);
        if (cols && cols->kind == V_LIST) {
            for (size_t i = 0; i < cols->as.sequence.count; i++) {
                if (i) buf_puts(out, " | ");
                br_dump_text(out, cols->as.sequence.items[i]);
            }
            buf_puts(out, "\n");
        }
        if (rows && rows->kind == V_LIST) {
            for (size_t r = 0; r < rows->as.sequence.count; r++) {
                Value *row = rows->as.sequence.items[r];
                for (int i = 0; i < indent; i++) buf_puts(out, "  ");
                if (row->kind == V_LIST) {
                    for (size_t i = 0; i < row->as.sequence.count; i++) {
                        if (i) buf_puts(out, " | ");
                        br_dump_text(out, row->as.sequence.items[i]);
                    }
                }
                buf_puts(out, "\n");
            }
        }
    } else if (tag_len == strlen("釦") && memcmp(tag, "釦", tag_len) == 0) {
        buf_puts(out, "[ ");
        br_dump_text(out, br_node_field(node, 1));
        buf_puts(out, " ]\n");
    } else if (tag_len == strlen("標") && memcmp(tag, "標", tag_len) == 0) {
        br_dump_text(out, br_node_field(node, 1));
        buf_puts(out, ": ");
        br_dump_text(out, br_node_field(node, 2));
        buf_puts(out, "\n");
    } else if (tag_len == strlen("貼") && memcmp(tag, "貼", tag_len) == 0) {
        buf_puts(out, "(");
        br_dump_text(out, br_node_field(node, 1));
        buf_puts(out, ")\n");
    } else if ((tag_len == strlen("棒") && memcmp(tag, "棒", tag_len) == 0) ||
               (tag_len == strlen("折") && memcmp(tag, "折", tag_len) == 0)) {
        br_dump_text(out, br_node_field(node, 1));
        buf_puts(out, " => ");
        br_dump_text(out, br_node_field(node, 2));
        buf_puts(out, "\n");
    } else if (tag_len == strlen("環") && memcmp(tag, "環", tag_len) == 0) {
        br_dump_text(out, br_node_field(node, 1));
        buf_puts(out, " / ");
        br_dump_text(out, br_node_field(node, 2));
        buf_puts(out, " · ");
        br_dump_text(out, br_node_field(node, 3));
        buf_puts(out, "\n");
    } else if (tag_len == strlen("進") && memcmp(tag, "進", tag_len) == 0) {
        br_dump_text(out, br_node_field(node, 1));
        buf_puts(out, " ");
        br_dump_text(out, br_node_field(node, 2));
        buf_puts(out, "/");
        br_dump_text(out, br_node_field(node, 3));
        buf_puts(out, "\n");
    }
}

static void br_dump_app(BrApp *app, Buf *out, int width) {
    /* Resolve the current scene first so the menu marker and status line use
     * the page number that the scene just returned, not the pre-dispatch value. */
    Value *node = NULL;
    if (!br_sync_scene(app, &node) || !node) {
        buf_puts(out, "EMBER BROWSER · ");
        if (app->title && app->title->kind == V_STR) {
            buf_put(out, app->title->as.string.data, app->title->as.string.len);
        }
        buf_printf(out, "\nERR %s\n", app->error);
        return;
    }
    buf_puts(out, "EMBER BROWSER · ");
    if (app->title && app->title->kind == V_STR) {
        buf_put(out, app->title->as.string.data, app->title->as.string.len);
    }
    buf_puts(out, "\n");
    buf_puts(out, "自绘界面树 · 无 HTML / CSS / JS\n");
    for (int i = 0; i < width; i++) buf_puts(out, "─");
    buf_puts(out, "\n");
    if (app->menu && app->menu->kind == V_LIST) {
        for (size_t i = 0; i < app->menu->as.sequence.count; i++) {
            Value *item = app->menu->as.sequence.items[i];
            Value *label = br_node_field(item, 0);
            Value *pv = br_node_field(item, 1);
            int pnum = pv && pv->kind == V_INT ? (int)pv->as.integer : (int)i;
            buf_printf(out, "%02zu %s%s\n", i + 1,
                       label && label->kind == V_STR ? label->as.string.data : "?",
                       app->page == pnum ? "  ◂" : "");
        }
        for (int i = 0; i < width; i++) buf_puts(out, "─");
        buf_puts(out, "\n");
    }
    br_dump_node(out, node, 0, width);
}

/* ---------------------------------------------------------------- shot */

static int br_shot(BrApp *app, const char *path, int width, int height,
                   float scale) {
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    size_t px_w = (size_t)(width * scale);
    size_t px_h = (size_t)(height * scale);
    CGContextRef cg = CGBitmapContextCreate(NULL, px_w, px_h, 8, 0, space,
                                            kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(space);
    if (!cg) {
        fprintf(stderr, "Ember error: cannot create bitmap context\n");
        return 2;
    }
    CGContextScaleCTM(cg, scale, scale);
    br_render(app, cg, (float)width, (float)height);
    CGImageRef image = CGBitmapContextCreateImage(cg);
    CGContextRelease(cg);
    if (!image) {
        fprintf(stderr, "Ember error: cannot create image\n");
        return 2;
    }
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(
        NULL, (const UInt8 *)path, (CFIndex)strlen(path), false);
    CGImageDestinationRef dest =
        CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL);
    if (!dest) {
        fprintf(stderr, "Ember error: cannot write `%s`\n", path);
        CFRelease(url);
        CGImageRelease(image);
        return 2;
    }
    CGImageDestinationAddImage(dest, image, NULL);
    bool ok = CGImageDestinationFinalize(dest);
    CFRelease(dest);
    CFRelease(url);
    CGImageRelease(image);
    if (!ok) {
        fprintf(stderr, "Ember error: cannot finalise `%s`\n", path);
        return 2;
    }
    return 0;
}

static int br_hits(BrApp *app, int width, int height) {
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGContextRef cg = CGBitmapContextCreate(NULL, (size_t)width, (size_t)height,
                                            8, 0, space,
                                            kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(space);
    if (!cg) return 2;
    br_render(app, cg, (float)width, (float)height);
    CGContextRelease(cg);
    for (size_t i = 0; i < app->last_hit_count; i++) {
        BrHit *h = &app->last_hits[i];
        Buf text;
        buf_init(&text);
        display_value(&text, h->command, 0);
        printf("%.0f\t%.0f\t%.0f\t%.0f\t%d\t%.*s\n", h->x, h->y, h->w, h->h,
               h->kind, (int)(text.len > 120 ? 120 : text.len),
               text.data ? text.data : "");
        buf_free(&text);
    }
    return 0;
}

/* ---------------------------------------------------------------- native */

static id br_sel_class(const char *name) { return (id)objc_getClass(name); }
static SEL br_sel(const char *name) { return sel_registerName(name); }

static id br_msg0(id obj, const char *name) {
    return ((id(*)(id, SEL))objc_msgSend)(obj, br_sel(name));
}

static void br_msg0v(id obj, const char *name) {
    ((void(*)(id, SEL))objc_msgSend)(obj, br_sel(name));
}

static void br_msg1v(id obj, const char *name, id arg) {
    ((void(*)(id, SEL, id))objc_msgSend)(obj, br_sel(name), arg);
}

static void br_msg1b(id obj, const char *name, signed char arg) {
    ((void(*)(id, SEL, signed char))objc_msgSend)(obj, br_sel(name), arg);
}

static id br_str(const char *text) {
    id cls = br_sel_class("NSString");
    return ((id(*)(id, SEL, const char *))objc_msgSend)(
        cls, br_sel("stringWithUTF8String:"), text);
}

static BrApp *g_br_app = NULL;
static id g_br_view = NULL;

static void br_view_set_needs_display(void) {
    if (g_br_view) br_msg1b(g_br_view, "setNeedsDisplay:", 1);
}

static void br_view_draw(id self, SEL cmd, CGRect rect) {
    (void)cmd;
    (void)rect;
    if (!g_br_app) return;
    id nsctx = br_msg0(br_sel_class("NSGraphicsContext"), "currentContext");
    CGContextRef cg = ((CGContextRef(*)(id, SEL))objc_msgSend)(
        nsctx, br_sel("CGContext"));
    CGRect bounds = ((CGRect(*)(id, SEL))objc_msgSend)(self, br_sel("bounds"));
    br_render(g_br_app, cg, bounds.size.width, bounds.size.height);
}

static void br_view_mouse_down(id self, SEL cmd, id event) {
    (void)cmd;
    if (!g_br_app) return;
    id window = br_msg0(self, "window");
    br_msg1v(window, "makeFirstResponder:", self);
    CGPoint in_window = ((CGPoint(*)(id, SEL))objc_msgSend)(
        event, br_sel("locationInWindow"));
    CGPoint point = ((CGPoint(*)(id, SEL, CGPoint, id))objc_msgSend)(
        self, br_sel("convertPoint:fromView:"), in_window, NULL);
    CGRect bounds = ((CGRect(*)(id, SEL))objc_msgSend)(self, br_sel("bounds"));
    float y = (float)(bounds.size.height - point.y);
    if (y < BR_TOPBAR &&
        point.x < bounds.size.width - 240) {
        ((void(*)(id, SEL, id))objc_msgSend)(window,
                                             br_sel("performWindowDragWithEvent:"),
                                             event);
        return;
    }
    br_click(g_br_app, (float)point.x, y);
    br_view_set_needs_display();
}

static void br_view_scroll(id self, SEL cmd, id event) {
    (void)self;
    (void)cmd;
    if (!g_br_app) return;
    double dy = ((double(*)(id, SEL))objc_msgSend)(event,
                                                   br_sel("scrollingDeltaY"));
    br_scroll(g_br_app, (float)(-dy));
    br_view_set_needs_display();
}

static void br_view_key(id self, SEL cmd, id event) {
    (void)self;
    (void)cmd;
    if (!g_br_app) return;
    unsigned long flags = ((unsigned long(*)(id, SEL))objc_msgSend)(
        event, br_sel("modifierFlags"));
    id chars = br_msg0(event, "characters");
    const char *utf8 = chars ? ((const char *(*)(id, SEL))objc_msgSend)(
                                   chars, br_sel("UTF8String"))
                             : NULL;
    if ((flags & (1UL << 20)) && utf8 && (utf8[0] == 'q' || utf8[0] == 'Q')) {
        br_msg1v(br_msg0(br_sel_class("NSApplication"), "sharedApplication"),
                 "terminate:", NULL);
        return;
    }
    if ((flags & (1UL << 20)) && utf8 && (utf8[0] == 'v' || utf8[0] == 'V')) {
        id pasteboard = br_msg0(br_sel_class("NSPasteboard"),
                                "generalPasteboard");
        id type = br_str("public.utf8-plain-text");
        id value = ((id(*)(id, SEL, id))objc_msgSend)(
            pasteboard, br_sel("stringForType:"), type);
        if (value) {
            const char *text = ((const char *(*)(id, SEL))objc_msgSend)(
                value, br_sel("UTF8String"));
            br_insert_text(g_br_app, text);
        }
        br_view_set_needs_display();
        return;
    }
    br_key(g_br_app, utf8);
    br_view_set_needs_display();
}

static signed char br_view_yes(id self, SEL cmd) {
    (void)self;
    (void)cmd;
    return 1;
}

static void br_window_will_close(id self, SEL cmd, id notification) {
    (void)self;
    (void)cmd;
    (void)notification;
    br_msg1v(br_msg0(br_sel_class("NSApplication"), "sharedApplication"),
             "terminate:", NULL);
}

static void br_native(BrApp *app, int width, int height, int plain) {
    g_br_app = app;
    id nsapp = br_msg0(br_sel_class("NSApplication"), "sharedApplication");
    ((void(*)(id, SEL, long))objc_msgSend)(
        nsapp, br_sel("setActivationPolicy:"), 0);

    Class delegateClass = objc_allocateClassPair((Class)br_sel_class("NSObject"),
                                                 "EmberWindowDelegate", 0);
    class_addMethod(delegateClass, br_sel("windowWillClose:"),
                    (IMP)br_window_will_close, "v@:@");
    objc_registerClassPair(delegateClass);
    id delegate = br_msg0((id)delegateClass, "new");

    unsigned long mask = plain ? 0 : (1 | 2 | 4 | 8 | (1UL << 15));
    CGRect rect = CGRectMake(0, 0, width, height);
    Class windowClass = (Class)br_sel_class("NSWindow");
    if (plain) {
        Class plainClass = objc_allocateClassPair((Class)br_sel_class("NSWindow"),
                                                  "EmberPlainWindow", 0);
        class_addMethod(plainClass, br_sel("canBecomeKeyWindow"),
                        (IMP)br_view_yes, "c@:");
        class_addMethod(plainClass, br_sel("canBecomeMainWindow"),
                        (IMP)br_view_yes, "c@:");
        objc_registerClassPair(plainClass);
        windowClass = plainClass;
    }
    id window = br_msg0((id)windowClass, "alloc");
    window = ((id(*)(id, SEL, CGRect, unsigned long, unsigned long, signed char))
                  objc_msgSend)(window,
                                br_sel("initWithContentRect:styleMask:backing:defer:"),
                                rect, mask, 2, 0);
    const char *window_title = "Ember Browser";
    if (app->title && app->title->kind == V_STR) {
        window_title = app->title->as.string.data;
    }
    if (!plain) {
        br_msg1v(window, "setTitle:", br_str(window_title));
        br_msg1b(window, "setTitlebarAppearsTransparent:", 1);
        ((void(*)(id, SEL, long))objc_msgSend)(
            window, br_sel("setTitleVisibility:"), 1);
    }
    ((void(*)(id, SEL, CGSize))objc_msgSend)(window, br_sel("setMinSize:"),
                                             CGSizeMake(900, 640));
    br_msg1v(window, "setDelegate:", delegate);
    br_msg0v(window, "center");

    Class viewClass = objc_allocateClassPair((Class)br_sel_class("NSView"),
                                             "EmberBrowserView", 0);
    class_addMethod(viewClass, br_sel("drawRect:"), (IMP)br_view_draw,
                    "v@:{CGRect={CGPoint=dd}{CGSize=dd}}");
    class_addMethod(viewClass, br_sel("mouseDown:"), (IMP)br_view_mouse_down,
                    "v@:@");
    class_addMethod(viewClass, br_sel("scrollWheel:"), (IMP)br_view_scroll,
                    "v@:@");
    class_addMethod(viewClass, br_sel("keyDown:"), (IMP)br_view_key, "v@:@");
    class_addMethod(viewClass, br_sel("acceptsFirstResponder"), (IMP)br_view_yes,
                    "c@:");
    class_addMethod(viewClass, br_sel("acceptsFirstMouse:"), (IMP)br_view_yes,
                    "c@:@");
    class_addMethod(viewClass, br_sel("isOpaque"), (IMP)br_view_yes, "c@:");
    objc_registerClassPair(viewClass);
    id view = br_msg0((id)viewClass, "alloc");
    view = ((id(*)(id, SEL, CGRect))objc_msgSend)(view,
                                                  br_sel("initWithFrame:"),
                                                  rect);
    br_msg1v(window, "setContentView:", view);
    br_msg1v(window, "makeFirstResponder:", view);
    br_msg1v(window, "makeKeyAndOrderFront:", NULL);
    g_br_view = view;
    ((void(*)(id, SEL, signed char))objc_msgSend)(
        nsapp, br_sel("activateIgnoringOtherApps:"), 1);
    br_msg0v(nsapp, "run");
}

/* ---------------------------------------------------------------- cli */

static const char *br_arg_value(int argc, char **argv, const char *name,
                                const char *fallback) {
    size_t n = strlen(name);
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], name) == 0 && i + 1 < argc) return argv[i + 1];
        if (strncmp(argv[i], name, n) == 0 && argv[i][n] == '=') {
            return argv[i] + n + 1;
        }
    }
    return fallback;
}

static int br_has_flag(int argc, char **argv, const char *name) {
    size_t n = strlen(name);
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], name) == 0) return 1;
        /* `--width=60` also carries the flag. */
        if (strncmp(argv[i], name, n) == 0 && argv[i][n] == '=') return 1;
    }
    return 0;
}

static int br_flag_number(int argc, char **argv, const char *name,
                          int fallback) {
    size_t n = strlen(name);
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], name) == 0 && i + 1 < argc) {
            return atoi(argv[i + 1]);
        }
        if (strncmp(argv[i], name, n) == 0 && argv[i][n] == '=') {
            return atoi(argv[i] + n + 1);
        }
    }
    return fallback;
}

/* Locate the program path among browser arguments.  Only flags that carry a
 * value may swallow the following argument; `--dump` / `--hits` / `--plain`
 * are bare switches.  Kept separate so the self test can cover it. */
static const char *br_program_path(int argc, char **argv) {
    static const char *const VALUE_FLAGS[] = {
        "--width", "--height", "--shot", "--page", "--scale",
    };
    for (int i = 0; i < argc; i++) {
        if (argv[i][0] == '-') {
            for (size_t f = 0; f < sizeof(VALUE_FLAGS) / sizeof(VALUE_FLAGS[0]);
                 f++) {
                if (strcmp(argv[i], VALUE_FLAGS[f]) == 0) {
                    i++;
                    break;
                }
            }
            continue;
        }
        return argv[i];
    }
    return NULL;
}

static int run_browser(int argc, char **argv) {
    int dump = br_has_flag(argc, argv, "--dump") || br_has_flag(argc, argv, "-d");
    int width = br_flag_number(argc, argv, "--width", 1180);
    int height = br_flag_number(argc, argv, "--height", 790);
    const char *shot = br_arg_value(argc, argv, "--shot", NULL);
    const char *path = br_program_path(argc, argv);
    if (!path) path = "app.emb";
    /* A program and its data directory form one unit.  Anchor relative file
     * access (notably `保存`) at the directory containing the program. */
    char path_buf[PATH_MAX];
    snprintf(path_buf, sizeof(path_buf), "%s", path);
    char *slash = strrchr(path_buf, '/');
    if (slash && slash != path_buf) {
        *slash = '\0';
        if (chdir(path_buf) == 0) {
            path = slash + 1;
        } else {
            *slash = '/';
        }
    }
    BrApp app;
    if (!br_app_init(&app, path)) {
        fprintf(stderr, "Ember error: %s\n", app.error);
        return 1;
    }
    int page = br_flag_number(argc, argv, "--page", -1);
    if (page >= 0) {
        Value *cmd = br_make_cmd(&app, "頁", page);
        br_dispatch(&app, cmd);
    }
    if (br_has_flag(argc, argv, "--hits")) {
        return br_hits(&app, width, height);
    }
    if (dump) {
        Buf out;
        buf_init(&out);
        int dump_width = br_has_flag(argc, argv, "--width") ? width : 100;
        br_dump_app(&app, &out, dump_width < 40 ? 40 : dump_width);
        if (out.len) fwrite(out.data, 1, out.len, stdout);
        buf_free(&out);
        return 0;
    }
    if (shot) {
        float scale = 2.0f;
        const char *scale_arg = br_arg_value(argc, argv, "--scale", NULL);
        if (scale_arg) scale = (float)atof(scale_arg);
        if (scale <= 0) scale = 2.0f;
        return br_shot(&app, shot, width, height, scale);
    }
    br_native(&app, width, height, br_has_flag(argc, argv, "--plain"));
    return 0;
}

#endif /* __APPLE__ */

/* ------------------------------------------------------------------------- */
/* Terminal grid and palette                                                 */
/* ------------------------------------------------------------------------- */

#define UI_DEFAULT_WIDTH 100
#define UI_DEFAULT_HEIGHT 30
#define UI_MIN_WIDTH 40
#define UI_MIN_HEIGHT 16

typedef struct {
    unsigned char r, g, b;
} Rgb;

typedef struct {
    uint32_t cp;
    Rgb fg;
    Rgb bg;
} Cell;

typedef struct {
    int w;
    int h;
    Cell *cells;
} Grid;

typedef struct {
    int x, y, w, h;
} EmberRect;

static const Rgb RGB_INK = {7, 6, 9};
static const Rgb RGB_BOARD = {11, 9, 12};
static const Rgb RGB_PANEL = {19, 16, 22};
static const Rgb RGB_LINE = {42, 32, 36};
static const Rgb RGB_FLAME = {255, 106, 31};
static const Rgb RGB_FLAME_SOFT = {255, 138, 61};
static const Rgb RGB_WARM = {243, 230, 211};
static const Rgb RGB_DIM = {147, 128, 116};
static const Rgb RGB_FAINT = {101, 83, 73};
static const Rgb RGB_GREEN = {143, 227, 168};
static const Rgb RGB_RED = {255, 90, 82};
static const Rgb RGB_AMBER = {255, 196, 107};

static int grid_width(uint32_t cp) {
    if (cp < 0x1100) return 1;
    if ((cp >= 0x1100 && cp <= 0x115F) ||
        (cp >= 0x2E80 && cp <= 0xA4CF) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) ||
        (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE30 && cp <= 0xFE4F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x1F300 && cp <= 0x1FAFF) ||
        (cp >= 0x20000 && cp <= 0x3FFFD)) {
        return 2;
    }
    return 1;
}

static Grid *grid_new(int w, int h) {
    Grid *g = xmalloc(sizeof(Grid));
    g->w = w > 0 ? w : 1;
    g->h = h > 0 ? h : 1;
    g->cells = xmalloc((size_t)g->w * (size_t)g->h * sizeof(Cell));
    for (int i = 0; i < g->w * g->h; i++) {
        g->cells[i].cp = ' ';
        g->cells[i].fg = RGB_WARM;
        g->cells[i].bg = RGB_INK;
    }
    return g;
}

static void grid_free(Grid *g) {
    free(g->cells);
    free(g);
}

static void grid_put(Grid *g, int x, int y, uint32_t cp, Rgb fg, Rgb bg) {
    if (cp < 0x20 || cp == 0x7F) cp = ' ';
    if (x < 0 || y < 0 || y >= g->h || x >= g->w) return;
    int width = grid_width(cp);
    if (x + width > g->w) return;
    Cell *cell = &g->cells[(size_t)y * (size_t)g->w + (size_t)x];
    cell->cp = cp;
    cell->fg = fg;
    cell->bg = bg;
    if (width == 2) {
        cell = &g->cells[(size_t)y * (size_t)g->w + (size_t)x + 1];
        cell->cp = 0;
        cell->fg = fg;
        cell->bg = bg;
    }
}

static void grid_fill(Grid *g, EmberRect r, uint32_t cp, Rgb fg, Rgb bg) {
    for (int y = r.y; y < r.y + r.h; y++) {
        for (int x = r.x; x < r.x + r.w; x++) {
            grid_put(g, x, y, cp, fg, bg);
        }
    }
}

static int grid_text_n(Grid *g, int x, int y, const char *text, size_t len,
                       Rgb fg, Rgb bg) {
    int cursor = x;
    size_t i = 0;
    while (i < len && y >= 0 && y < g->h) {
        size_t before = i;
        uint32_t cp = 0;
        if (!utf8_decode((const unsigned char *)text, len, &i, &cp)) {
            i = before + 1;
            cp = '?';
        }
        if (cp == '\n') break;
        if (cp == 0) continue;
        if (cp < 0x20 || cp == 0x7F) cp = ' ';
        grid_put(g, cursor, y, cp, fg, bg);
        cursor += grid_width(cp);
    }
    return cursor;
}

static int grid_text(Grid *g, int x, int y, const char *text, Rgb fg, Rgb bg) {
    return grid_text_n(g, x, y, text, strlen(text), fg, bg);
}

static int utf8_text_width(const char *text, size_t len) {
    size_t i = 0;
    int width = 0;
    while (i < len) {
        size_t before = i;
        uint32_t cp = 0;
        if (!utf8_decode((const unsigned char *)text, len, &i, &cp)) {
            i = before + 1;
            continue;
        }
        width += grid_width(cp);
    }
    return width;
}

static void grid_text_fit(Grid *g, int x, int y, const char *text, size_t len,
                          int max_width, Rgb fg, Rgb bg) {
    if (max_width <= 0 || y < 0 || y >= g->h) return;
    int cursor = x;
    int used = 0;
    size_t i = 0;
    while (i < len) {
        size_t before = i;
        uint32_t cp = 0;
        if (!utf8_decode((const unsigned char *)text, len, &i, &cp)) {
            i = before + 1;
            cp = '?';
        }
        if (cp == '\n' || cp == 0) break;
        if (cp < 0x20 || cp == 0x7F) cp = ' ';
        int w = grid_width(cp);
        if (used + w > max_width) break;
        grid_put(g, cursor, y, cp, fg, bg);
        cursor += w;
        used += w;
    }
}

static void grid_right_text(Grid *g, EmberRect r, int y, const char *text, Rgb fg,
                            Rgb bg) {
    int width = utf8_text_width(text, strlen(text));
    int x = r.x + r.w - width - 1;
    if (x >= r.x) grid_text(g, x, y, text, fg, bg);
}

static void grid_frame(Grid *g, EmberRect r, Rgb border, Rgb bg, const char *title,
                       Rgb title_fg) {
    grid_fill(g, r, ' ', RGB_WARM, bg);
    if (r.w < 2 || r.h < 2) return;
    int right = r.x + r.w - 1;
    int bottom = r.y + r.h - 1;
    for (int x = r.x + 1; x < right; x++) {
        grid_put(g, x, r.y, 0x2500, border, bg);
        grid_put(g, x, bottom, 0x2500, border, bg);
    }
    for (int y = r.y + 1; y < bottom; y++) {
        grid_put(g, r.x, y, 0x2502, border, bg);
        grid_put(g, right, y, 0x2502, border, bg);
    }
    grid_put(g, r.x, r.y, 0x250C, border, bg);
    grid_put(g, right, r.y, 0x2510, border, bg);
    grid_put(g, r.x, bottom, 0x2514, border, bg);
    grid_put(g, right, bottom, 0x2518, border, bg);
    if (title && r.w > 4) {
        grid_text_fit(g, r.x + 2, r.y, title, strlen(title), r.w - 4, title_fg,
                      bg);
    }
}

static EmberRect rect_inset(EmberRect r, int n) {
    EmberRect out = {r.x + n, r.y + n, r.w - n * 2, r.h - n * 2};
    if (out.w < 0) out.w = 0;
    if (out.h < 0) out.h = 0;
    return out;
}

static EmberRect panel(Grid *g, EmberRect r, const char *title, Rgb border, Rgb title_fg,
                  Rgb bg) {
    grid_frame(g, r, border, bg, title, title_fg);
    return rect_inset(r, 1);
}

static void grid_plain(Grid *g, Buf *out) {
    for (int y = 0; y < g->h; y++) {
        int last = -1;
        for (int x = 0; x < g->w; x++) {
            Cell *c = &g->cells[(size_t)y * (size_t)g->w + (size_t)x];
            if (c->cp != 0 && c->cp != ' ') last = x;
        }
        for (int x = 0; x <= last; x++) {
            Cell *c = &g->cells[(size_t)y * (size_t)g->w + (size_t)x];
            if (c->cp) buf_put_cp(out, c->cp);
        }
        buf_putc(out, '\n');
    }
}

static void grid_ansi(Grid *g, Buf *out) {
    for (int y = 0; y < g->h; y++) {
        Rgb fg = {0, 0, 0};
        Rgb bg = {0, 0, 0};
        int have_color = 0;
        for (int x = 0; x < g->w; x++) {
            Cell *c = &g->cells[(size_t)y * (size_t)g->w + (size_t)x];
            if (c->cp == 0) continue;
            if (!have_color || fg.r != c->fg.r || fg.g != c->fg.g ||
                fg.b != c->fg.b || bg.r != c->bg.r || bg.g != c->bg.g ||
                bg.b != c->bg.b) {
                buf_printf(out, "\x1b[38;2;%u;%u;%um\x1b[48;2;%u;%u;%um",
                           (unsigned)c->fg.r, (unsigned)c->fg.g,
                           (unsigned)c->fg.b, (unsigned)c->bg.r,
                           (unsigned)c->bg.g, (unsigned)c->bg.b);
                fg = c->fg;
                bg = c->bg;
                have_color = 1;
            }
            buf_put_cp(out, c->cp);
        }
        buf_puts(out, "\x1b[0m\n");
    }
}

/* ------------------------------------------------------------------------- */
/* Text line helpers                                                         */
/* ------------------------------------------------------------------------- */

static size_t line_count_n(const char *s, size_t len) {
    if (len == 0) return 0;
    size_t count = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '\n') count++;
    }
    if (s[len - 1] != '\n') count++;
    return count;
}

static bool line_at(const char *s, size_t len, size_t index, const char **out,
                    size_t *out_len) {
    size_t line = 0;
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || s[i] == '\n') {
            if (line == index) {
                size_t end = i;
                if (end > start && s[end - 1] == '\r') end--;
                *out = s + start;
                *out_len = end - start;
                return true;
            }
            line++;
            start = i + 1;
            if (i == len) break;
        }
    }
    return false;
}

/* ------------------------------------------------------------------------- */
/* UI state                                                                  */
/* ------------------------------------------------------------------------- */

typedef struct {
    char *source;
    size_t source_len;
    char *output;
    size_t output_len;
    int had_error;
    int ran;
    char status[512];
    int example;
    int help;
    int runs;
} UiState;

static void ui_state_init(UiState *state) {
    memset(state, 0, sizeof(*state));
    state->source = xstrdup(SAMPLES[0].source);
    state->source_len = strlen(state->source);
    state->output = xstrdup("");
    state->output_len = 0;
    state->example = 1;
    snprintf(state->status, sizeof(state->status), "準備完了 · 命令を入力");
}

static void ui_state_free(UiState *state) {
    free(state->source);
    free(state->output);
    state->source = NULL;
    state->output = NULL;
}

static void ui_set_source(UiState *state, const char *source, size_t len,
                          int example) {
    char *copy = xmalloc(len + 1);
    if (len) memcpy(copy, source, len);
    copy[len] = '\0';
    free(state->source);
    state->source = copy;
    state->source_len = len;
    state->example = example;
}

static void ui_execute(UiState *state) {
    Arena arena;
    arena_init(&arena);
    Buf out;
    buf_init(&out);
    EmberError err = {0};
    bool ok = run_source(&arena, state->source, state->source_len, &out, &err);
    if (!ok) {
        if (out.len && out.data[out.len - 1] != '\n') buf_putc(&out, '\n');
        err_render(&err, &out);
        state->had_error = 1;
        snprintf(state->status, sizeof(state->status), "実行 · 誤り · 行 %d",
                 err.line);
    } else {
        size_t produced = line_count_n(out.data ? out.data : "", out.len);
        state->had_error = 0;
        if (produced == 0) {
            snprintf(state->status, sizeof(state->status),
                     "実行 · 成功 · 出力なし");
        } else {
            snprintf(state->status, sizeof(state->status),
                     "実行 · 成功 · 出力 %zu 行", produced);
        }
    }
    free(state->output);
    state->output = xmalloc(out.len + 1);
    if (out.len && out.data) memcpy(state->output, out.data, out.len);
    state->output[out.len] = '\0';
    state->output_len = out.len;
    buf_free(&out);
    arena_free(&arena);
    state->ran = 1;
    state->runs++;
}

static void ui_load_example(UiState *state, int number) {
    if (number < 1 || number > (int)(sizeof(SAMPLES) / sizeof(SAMPLES[0]))) {
        snprintf(state->status, sizeof(state->status),
                 "例 · 1 から 4 の番号を指定");
        state->help = 0;
        return;
    }
    ui_set_source(state, SAMPLES[number - 1].source,
                  strlen(SAMPLES[number - 1].source), number);
    state->help = 0;
    ui_execute(state);
    snprintf(state->status, sizeof(state->status),
             "例 %d · %s を読み込み、実行しました", number,
             SAMPLES[number - 1].name);
}

static void ui_clear_output(UiState *state) {
    free(state->output);
    state->output = xstrdup("");
    state->output_len = 0;
    state->had_error = 0;
    state->ran = 0;
    state->help = 0;
    snprintf(state->status, sizeof(state->status),
             "クリア · 読取を消去しました");
}

static void ui_toggle_help(UiState *state) {
    state->help = !state->help;
    if (state->help) {
        snprintf(state->status, sizeof(state->status),
                 "ヘルプ · もう一度 ヘルプ で戻る");
    } else {
        snprintf(state->status, sizeof(state->status),
                 "準備完了 · 命令を入力");
    }
}

static void ui_edit_source(UiState *state, int ansi) {
    Buf buffer;
    buf_init(&buffer);
    size_t lines = 0;
    if (ansi) fputs("\x1b[2J\x1b[H", stdout);
    fputs("編集 — 行を入力し、:終了 で確定します。\n", stdout);
    fflush(stdout);
    char *line = NULL;
    size_t cap = 0;
    for (;;) {
        printf("%3zu │ ", lines + 1);
        fflush(stdout);
        ssize_t n = getline(&line, &cap, stdin);
        if (n < 0) break;
        size_t len = (size_t)n;
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            len--;
        }
        char *plain = xmalloc(len + 1);
        if (len) memcpy(plain, line, len);
        plain[len] = '\0';
        char *trimmed = plain;
        while (*trimmed == ' ' || *trimmed == '\t') trimmed++;
        char *tail = trimmed + strlen(trimmed);
        while (tail > trimmed && isspace((unsigned char)tail[-1])) *--tail = '\0';
        if (strcmp(trimmed, ":終了") == 0) {
            free(plain);
            break;
        }
        buf_put(&buffer, line, len);
        buf_putc(&buffer, '\n');
        lines++;
        free(plain);
    }
    free(line);

    if (lines > 0) {
        ui_set_source(state, buffer.data ? buffer.data : "", buffer.len, 0);
        free(state->output);
        state->output = xstrdup("");
        state->output_len = 0;
        state->had_error = 0;
        state->ran = 0;
        snprintf(state->status, sizeof(state->status),
                 "編集 · %zu 行を確定しました", lines);
    } else {
        snprintf(state->status, sizeof(state->status), "編集 · 変更なし");
    }
    buf_free(&buffer);

    putchar('\n');
    puts("編集内容:");
    size_t total = line_count_n(state->source, state->source_len);
    for (size_t i = 0; i < total && i < 24; i++) {
        const char *text = NULL;
        size_t len = 0;
        if (!line_at(state->source, state->source_len, i, &text, &len)) break;
        printf("%3zu │ %.*s\n", i + 1, (int)len, text);
    }
    if (total > 24) printf("    │ … 全 %zu 行\n", total);
    fflush(stdout);
}

/* ------------------------------------------------------------------------- */
/* Palette drawing                                                           */
/* ------------------------------------------------------------------------- */

static const char *ui_sample_name(const UiState *state) {
    if (state->example >= 1 && state->example <= 4) {
        return SAMPLES[state->example - 1].name;
    }
    return "編集中.emb";
}

static void draw_header(Grid *g, int width) {
    EmberRect r = {0, 0, width, 2};
    grid_fill(g, r, ' ', RGB_WARM, RGB_PANEL);
    const char *left = "◆ EMBER / レンズ";
    grid_text(g, 2, 0, left, RGB_FLAME, RGB_PANEL);
    const char *title = "Ember Lens 端末";
    int title_w = utf8_text_width(title, strlen(title));
    int title_x = (width - title_w) / 2;
    if (title_x > 2 + utf8_text_width(left, strlen(left)) + 3) {
        grid_text(g, title_x, 0, title, RGB_WARM, RGB_PANEL);
    }
    grid_right_text(g, r, 0, "端末版 v0.3", RGB_DIM, RGB_PANEL);
    if (width > 20) {
        int room = width - 4;
        if (width >= 70) room = width - 30;
        grid_text_fit(g, 2, 1, "日本語キーワード · C11 単体実行",
                      strlen("日本語キーワード · C11 単体実行"), room, RGB_DIM,
                      RGB_PANEL);
        if (width >= 70) {
            grid_right_text(g, r, 1, "ember · 127.0.0.1:8132", RGB_FAINT,
                            RGB_PANEL);
        }
    }
}

static void draw_address(Grid *g, int width) {
    EmberRect r = {0, 2, width, 1};
    grid_fill(g, r, ' ', RGB_WARM, RGB_BOARD);
    grid_text(g, 2, 2, "住所", RGB_FAINT, RGB_BOARD);
    int end = grid_text(g, 7, 2, "ember://lens", RGB_FLAME_SOFT, RGB_BOARD);
    grid_text(g, end + 2, 2, "│", RGB_LINE, RGB_BOARD);
    if (width >= 70) {
        grid_right_text(g, r, 2, "[実行] [例 N] [クリア] [編集] [ヘルプ] [終了]",
                        RGB_FAINT, RGB_BOARD);
    }
}

static void draw_status(Grid *g, int width, int height, const UiState *state) {
    EmberRect r = {0, height - 1, width, 1};
    grid_fill(g, r, ' ', RGB_DIM, RGB_PANEL);
    grid_text(g, 2, height - 1, "状態", RGB_FAINT, RGB_PANEL);
    int x = grid_text(g, 7, height - 1, "·", RGB_LINE, RGB_PANEL);
    Rgb accent = state->had_error ? RGB_RED : RGB_GREEN;
    int status_room = width - (x + 2) - 2;
    int show_right = width >= 64;
    if (show_right) status_room = width - (x + 2) - 32;
    if (status_room < 6) status_room = 6;
    grid_text_fit(g, x + 2, height - 1, state->status, strlen(state->status),
                  status_room, accent, RGB_PANEL);
    if (show_right) {
        size_t lines = line_count_n(state->source, state->source_len);
        char right[128];
        if (state->example > 0) {
            snprintf(right, sizeof(right), "例 %d · %zu 行 · 実行 %d 回",
                     state->example, lines, state->runs);
        } else {
            snprintf(right, sizeof(right), "手編集 · %zu 行 · 実行 %d 回", lines,
                     state->runs);
        }
        grid_right_text(g, r, height - 1, right, RGB_FAINT, RGB_PANEL);
    }
}

static void draw_brand(Grid *g, EmberRect r) {
    EmberRect content = panel(g, r, "EMBER", RGB_LINE, RGB_FLAME, RGB_INK);
    if (content.h <= 0) return;
    grid_text_fit(g, content.x + 1, content.y, "Ember Lens 端末",
                  strlen("Ember Lens 端末"), content.w - 1, RGB_WARM, RGB_INK);
    if (content.h >= 2) {
        grid_text_fit(g, content.x + 1, content.y + 1, "C11 · パターン光学",
                      strlen("C11 · パターン光学"), content.w - 1, RGB_DIM,
                      RGB_INK);
    }
}

static void draw_samples(Grid *g, EmberRect r, const UiState *state) {
    int current = state->example;
    char title[64];
    snprintf(title, sizeof(title), "信号見本 · %d/4", current > 0 ? current : 1);
    EmberRect content = panel(g, r, title, RGB_LINE, RGB_FLAME_SOFT, RGB_INK);
    if (content.h <= 0) return;
    for (int i = 0; i < 4 && i < content.h; i++) {
        int selected = current == i + 1;
        char text[128];
        snprintf(text, sizeof(text), "%s %d %s", selected ? "▸" : " ",
                 i + 1, SAMPLES[i].title);
        grid_text_fit(g, content.x, content.y + i, text, strlen(text),
                      content.w, selected ? RGB_FLAME : RGB_WARM, RGB_INK);
    }
}

static void draw_lens(Grid *g, EmberRect r, const UiState *state) {
    size_t branches = 0;
    size_t total = line_count_n(state->source, state->source_len);
    for (size_t i = 0; i < total; i++) {
        const char *text = NULL;
        size_t len = 0;
        if (!line_at(state->source, state->source_len, i, &text, &len)) break;
        size_t k = 0;
        while (k < len && (text[k] == ' ' || text[k] == '\t')) k++;
        if (k < len && text[k] == '|') branches++;
    }
    char title[64];
    snprintf(title, sizeof(title), "パターンレンズ · %zu 枝", branches);
    EmberRect content = panel(g, r, title, RGB_LINE, RGB_AMBER, RGB_INK);
    if (content.h <= 0) return;
    if (branches == 0) {
        grid_text_fit(g, content.x + 1, content.y, "（一致枝なし）",
                      strlen("（一致枝なし）"), content.w - 1, RGB_FAINT,
                      RGB_INK);
        return;
    }
    int row = 0;
    for (size_t i = 0; i < total && row < content.h; i++) {
        const char *text = NULL;
        size_t len = 0;
        if (!line_at(state->source, state->source_len, i, &text, &len)) break;
        size_t k = 0;
        while (k < len && (text[k] == ' ' || text[k] == '\t')) k++;
        if (k >= len || text[k] != '|') continue;
        char prefix[32];
        snprintf(prefix, sizeof(prefix), "%3zu ", i + 1);
        int x = grid_text(g, content.x, content.y + row, prefix, RGB_FAINT,
                          RGB_INK);
        grid_text_fit(g, x, content.y + row, text + k, len - k,
                      content.x + content.w - x, RGB_DIM, RGB_INK);
        row++;
    }
}

static void draw_notes(Grid *g, EmberRect r) {
    EmberRect content = panel(g, r, "注記", RGB_LINE, RGB_DIM, RGB_INK);
    if (content.h <= 0) return;
    const char *notes[] = {
        "実行    ソース評価",
        "例 N    見本を読込",
        "クリア  読取を消去",
        "ヘルプ  操作の案内",
        "編集    複数行 :終了",
        "終了    端末を閉じる",
    };
    for (int i = 0; i < 6 && i < content.h; i++) {
        grid_text_fit(g, content.x + 1, content.y + i, notes[i],
                      strlen(notes[i]), content.w - 1, RGB_DIM, RGB_INK);
    }
}

static void draw_editor(Grid *g, EmberRect r, const UiState *state) {
    size_t lines = line_count_n(state->source, state->source_len);
    char title[160];
    snprintf(title, sizeof(title), "編集 · %s · %zu 行", ui_sample_name(state),
             lines);
    EmberRect content = panel(g, r, title, RGB_LINE, RGB_FLAME, RGB_INK);
    if (content.h <= 0) return;
    if (lines == 0) {
        grid_text_fit(g, content.x + 1, content.y,
                      "（空 · 編集 で入力）", strlen("（空 · 編集 で入力）"),
                      content.w - 1, RGB_FAINT, RGB_INK);
        return;
    }
    for (size_t i = 0; i < lines && (int)i < content.h; i++) {
        const char *text = NULL;
        size_t len = 0;
        if (!line_at(state->source, state->source_len, i, &text, &len)) break;
        char prefix[32];
        snprintf(prefix, sizeof(prefix), "%3zu ", i + 1);
        int x = grid_text(g, content.x, content.y + (int)i, prefix, RGB_FAINT,
                          RGB_INK);
        Rgb fg = i + 1 == lines ? RGB_WARM : RGB_DIM;
        grid_text_fit(g, x, content.y + (int)i, text, len,
                      content.x + content.w - x, fg, RGB_INK);
    }
    if ((int)lines > content.h) {
        char more[96];
        snprintf(more, sizeof(more), "… 全 %zu 行（編集 で確認）", lines);
        grid_text_fit(g, content.x + 1, content.y + content.h - 1, more,
                      strlen(more), content.w - 1, RGB_AMBER, RGB_INK);
    }
}

static void draw_output(Grid *g, EmberRect r, const UiState *state) {
    const char *label = state->had_error
                            ? "光学読取 · 誤り"
                            : (state->ran ? "光学読取 · 成功"
                                          : "光学読取 · 待機");
    Rgb tone = state->had_error ? RGB_RED
                                : (state->ran ? RGB_GREEN : RGB_AMBER);
    EmberRect content = panel(g, r, label, RGB_LINE, tone, RGB_INK);
    if (content.h <= 0) return;
    if (!state->ran) {
        grid_text_fit(g, content.x + 1, content.y,
                      "（まだ実行していません · 実行 で評価）",
                      strlen("（まだ実行していません · 実行 で評価）"),
                      content.w - 1, RGB_FAINT, RGB_INK);
        return;
    }
    size_t lines = line_count_n(state->output, state->output_len);
    if (lines == 0) {
        grid_text_fit(g, content.x + 1, content.y, "（出力なし）",
                      strlen("（出力なし）"), content.w - 1, RGB_FAINT,
                      RGB_INK);
        return;
    }
    size_t start = lines > (size_t)content.h ? lines - (size_t)content.h : 0;
    for (size_t i = start; i < lines; i++) {
        const char *text = NULL;
        size_t len = 0;
        if (!line_at(state->output, state->output_len, i, &text, &len)) break;
        Rgb fg = (len >= 11 && memcmp(text, "Ember error", 11) == 0)
                     ? RGB_RED
                     : RGB_WARM;
        grid_text_fit(g, content.x + 1, content.y + (int)(i - start), text,
                      len, content.w - 1, fg, RGB_INK);
    }
}

static void draw_buttons(Grid *g, EmberRect r) {
    grid_fill(g, r, ' ', RGB_WARM, RGB_BOARD);
    if (r.h <= 0) return;
    const char *labels[] = {" 実行 ", " 例 1..4 ", " クリア ",
                            " 編集 ", " ヘルプ ", " 終了 "};
    int x = r.x + 1;
    for (int i = 0; i < 6; i++) {
        int width = utf8_text_width(labels[i], strlen(labels[i]));
        int total = width + 2;
        if (x + total > r.x + r.w) break;
        Rgb fg = i == 0 ? RGB_INK : RGB_WARM;
        Rgb bg = i == 0 ? RGB_FLAME : RGB_PANEL;
        grid_text(g, x, r.y, "[", RGB_LINE, RGB_BOARD);
        grid_fill(g, (EmberRect){x + 1, r.y, width, 1}, ' ', fg, bg);
        grid_text(g, x + 1, r.y, labels[i], fg, bg);
        grid_text(g, x + 1 + width, r.y, "]", RGB_LINE, RGB_BOARD);
        x += total + 1;
    }
}

static void draw_help(Grid *g, int width, int height) {
    int w = width - 4;
    if (w > 72) w = 72;
    if (w < 24) w = 24;
    int h = height - 2;
    if (h > 21) h = 21;
    if (h < 10) h = 10;
    EmberRect r = {(width - w) / 2, (height - h) / 2, w, h};
    grid_frame(g, r, RGB_FLAME, RGB_BOARD, "ヘルプ — Ember 端末", RGB_FLAME);
    EmberRect content = rect_inset(r, 1);
    if (content.h <= 0) return;
    const char *lines[] = {
        "命令（行頭に入力）",
        "",
        "  実行        現在のソースを評価して読取へ",
        "  例 N        例 1..4 を読み込んで実行",
        "  クリア      読取を消去",
        "  ヘルプ      この案内を開閉",
        "  編集        複数行編集（:終了 で確定）",
        "  終了        端末を閉じる",
        "",
        "短縮: 例 1 = hello、例 2 = patterns、",
        "      例 3 = recursion、例 4 = closures。",
        "",
        "Ember は日本語キーワードの関数型言語。",
        "  束縛、一致 … 対象 | 但し、表示、無",
        "  適用は並置（f x）、値は不変。",
        "",
        "この画面は C11 の ANSI 描画器が直接描く。",
        "外部 UI ファイル・スクリプトは不要。",
    };
    for (int i = 0; i < (int)(sizeof(lines) / sizeof(lines[0])); i++) {
        if (i >= content.h) break;
        Rgb fg = (i == 0 || i == 9) ? RGB_AMBER : RGB_WARM;
        grid_text_fit(g, content.x + 1, content.y + i, lines[i],
                      strlen(lines[i]), content.w - 1, fg, RGB_BOARD);
    }
}

static Grid *render_ui(const UiState *state, int width, int height) {
    if (width < UI_MIN_WIDTH) width = UI_MIN_WIDTH;
    if (height < UI_MIN_HEIGHT) height = UI_MIN_HEIGHT;
    Grid *g = grid_new(width, height);
    draw_header(g, width);
    draw_address(g, width);

    int body_y = 3;
    int body_h = height - 4;
    if (body_h < 1) body_h = 1;
    int side_w = width >= 78 ? 27 : (width >= 58 ? 22 : 18);
    if (side_w > width - 22) side_w = width - 22;
    if (side_w < 14) side_w = 14;

    int brand_h, samples_h, notes_h, lens_h;
    if (body_h >= 20) {
        brand_h = 4;
        samples_h = 6;
        notes_h = 8;
    } else {
        brand_h = 3;
        samples_h = 4;
        notes_h = 4;
    }
    lens_h = body_h - brand_h - samples_h - notes_h;
    while (lens_h < 3 && notes_h > 2) {
        notes_h--;
        lens_h++;
    }
    while (lens_h < 3 && samples_h > 2) {
        samples_h--;
        lens_h++;
    }
    if (lens_h < 0) lens_h = 0;

    int y = body_y;
    draw_brand(g, (EmberRect){0, y, side_w, brand_h});
    y += brand_h;
    draw_samples(g, (EmberRect){0, y, side_w, samples_h}, state);
    y += samples_h;
    draw_lens(g, (EmberRect){0, y, side_w, lens_h}, state);
    y += lens_h;
    draw_notes(g, (EmberRect){0, y, side_w, body_h - (y - body_y)});

    int stage_x = side_w;
    int stage_w = width - side_w;
    int avail = body_h - 1;
    if (avail < 1) avail = 1;
    int editor_h = avail * 58 / 100;
    if (editor_h < 4) editor_h = 4;
    if (editor_h > avail - 3) editor_h = avail - 3;
    if (editor_h < 1) editor_h = 1;
    int output_h = avail - editor_h;
    if (output_h < 1) output_h = 1;

    draw_editor(g, (EmberRect){stage_x, body_y, stage_w, editor_h}, state);
    draw_output(g,
                (EmberRect){stage_x, body_y + editor_h, stage_w, output_h}, state);
    draw_buttons(g,
                 (EmberRect){stage_x, height - 2, stage_w, 1});

    draw_status(g, width, height, state);
    if (state->help) draw_help(g, width, height);
    return g;
}

static char *ui_dump(const UiState *state, int width, int height) {
    Grid *g = render_ui(state, width, height);
    Buf out;
    buf_init(&out);
    grid_plain(g, &out);
    grid_free(g);
    return buf_steal(&out);
}

/* ------------------------------------------------------------------------- */
/* Browser loop                                                              */
/* ------------------------------------------------------------------------- */

static bool has_flag(int argc, char **argv, const char *name) {
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], name) == 0) return true;
    }
    return false;
}

static int flag_number(int argc, char **argv, const char *name, int fallback) {
    size_t n = strlen(name);
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], name) == 0 && i + 1 < argc) {
            char *end = NULL;
            long v = strtol(argv[i + 1], &end, 10);
            if (end && *end == '\0') return (int)v;
        } else if (strncmp(argv[i], name, n) == 0 && argv[i][n] == '=') {
            char *end = NULL;
            long v = strtol(argv[i] + n + 1, &end, 10);
            if (end && *end == '\0') return (int)v;
        }
    }
    return fallback;
}

static void terminal_size(int *width, int *height) {
    int w = UI_DEFAULT_WIDTH;
    int h = UI_DEFAULT_HEIGHT;
    const char *cols = getenv("COLUMNS");
    const char *rows = getenv("LINES");
    if (cols) {
        char *end = NULL;
        long v = strtol(cols, &end, 10);
        if (end && *end == '\0' && v > 0) w = (int)v;
    }
    if (rows) {
        char *end = NULL;
        long v = strtol(rows, &end, 10);
        if (end && *end == '\0' && v > 0) h = (int)v;
    }
    struct winsize ws;
    if ((!cols || !rows) &&
        ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 &&
        ws.ws_row > 0) {
        if (!cols) w = ws.ws_col;
        if (!rows) h = ws.ws_row;
    }
    *width = w < UI_MIN_WIDTH ? UI_MIN_WIDTH : w;
    *height = h < UI_MIN_HEIGHT ? UI_MIN_HEIGHT : h;
}

static void ui_draw_frame(const UiState *state, int width, int height,
                          int ansi) {
    if (ansi) fputs("\x1b[2J\x1b[H", stdout);
    Grid *g = render_ui(state, width, height > 1 ? height - 1 : height);
    Buf out;
    buf_init(&out);
    if (ansi) grid_ansi(g, &out);
    else grid_plain(g, &out);
    if (out.len) fwrite(out.data, 1, out.len, stdout);
    buf_free(&out);
    grid_free(g);
    if (ansi) {
        fputs("\x1b[0m命令> ", stdout);
    } else {
        fputs("命令> ", stdout);
    }
    fflush(stdout);
}

static char *trim_command(char *line) {
    while (*line == ' ' || *line == '\t' || *line == '\r') line++;
    char *end = line + strlen(line);
    while (end > line && isspace((unsigned char)end[-1])) *--end = '\0';
    return line;
}

static int run_ui(int argc, char **argv) {
    int dump_mode = has_flag(argc, argv, "--dump") ||
                    has_flag(argc, argv, "-d");
    int width = 0;
    int height = 0;
    terminal_size(&width, &height);
    width = flag_number(argc, argv, "--width", width);
    height = flag_number(argc, argv, "--height", height);
    if (width < UI_MIN_WIDTH) width = UI_MIN_WIDTH;
    if (height < UI_MIN_HEIGHT) height = UI_MIN_HEIGHT;

    UiState state;
    ui_state_init(&state);
    if (dump_mode) {
        char *text = ui_dump(&state, width, height);
        fputs(text, stdout);
        free(text);
        ui_state_free(&state);
        return 0;
    }

    int ansi = isatty(STDOUT_FILENO) != 0;
    char *line = NULL;
    size_t cap = 0;
    for (;;) {
        ui_draw_frame(&state, width, height, ansi);
        ssize_t n = getline(&line, &cap, stdin);
        if (n < 0) break;
        char *command = trim_command(line);
        if (*command == '\0') continue;
        if (strcmp(command, "終了") == 0) break;
        if (strcmp(command, "実行") == 0) {
            state.help = 0;
            ui_execute(&state);
        } else if (strcmp(command, "ヘルプ") == 0) {
            ui_toggle_help(&state);
        } else if (strcmp(command, "クリア") == 0) {
            ui_clear_output(&state);
        } else if (strcmp(command, "編集") == 0) {
            state.help = 0;
            ui_edit_source(&state, ansi);
        } else if (strncmp(command, "例", strlen("例")) == 0) {
            char *rest = command + strlen("例");
            while (*rest == ' ' || *rest == '\t') rest++;
            if (*rest == '\0') {
                snprintf(state.status, sizeof(state.status),
                         "例 · 番号を指定（1..4）");
                state.help = 0;
            } else {
                char *end = NULL;
                long number = strtol(rest, &end, 10);
                if (!end || *end != '\0') {
                    snprintf(state.status, sizeof(state.status),
                             "例 · `%s` は番号ではありません", rest);
                    state.help = 0;
                } else {
                    ui_load_example(&state, (int)number);
                }
            }
        } else {
            state.help = 0;
            snprintf(state.status, sizeof(state.status),
                     "不明な命令: %s · ヘルプ で一覧", command);
        }
    }
    free(line);
    ui_state_free(&state);
    if (ansi) fputs("\x1b[0m", stdout);
    fputs("\n端末を終了しました。\n", stdout);
    fflush(stdout);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* HTTP service                                                              */
/* ------------------------------------------------------------------------- */

static const char UI_CONTRACT[] =
    "Ember Lens — C11 built-in ANSI terminal\n"
    "\n"
    "size      : 100x30 default (min 40x16)\n"
    "panels    : 題帯 / 住所帯 / 側欄 / 編集 / 光学読取 / 釦帯 / 状態帯\n"
    "commands  : 実行 / 例 N / クリア / ヘルプ / 編集 / 終了\n"
    "host files: none (layout, examples and renderer are compiled in)\n";

static bool send_all(int fd, const void *data, size_t len) {
    const unsigned char *p = data;
    while (len > 0) {
        ssize_t n = send(fd, p, len, 0);
        if (n <= 0) return false;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return true;
}

static const char *reason_phrase(int code) {
    switch (code) {
        case 200: return "OK";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 413: return "Payload Too Large";
        case 431: return "Request Header Fields Too Large";
        default: return "Error";
    }
}

static void http_respond(int fd, int code, const char *content_type,
                         const char *body, size_t body_len,
                         const char *extra_header) {
    char header[1024];
    int n = snprintf(header, sizeof(header),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n"
                     "Cache-Control: no-store\r\n"
                     "%s"
                     "\r\n",
                     code, reason_phrase(code), content_type, body_len,
                     extra_header ? extra_header : "");
    if (n > 0) {
        size_t header_len = (size_t)n;
        if (header_len >= sizeof(header)) header_len = sizeof(header) - 1;
        (void)send_all(fd, header, header_len);
        if (body_len) (void)send_all(fd, body, body_len);
    }
}

static char *find_bytes(char *haystack, size_t hay_len, const char *needle,
                        size_t needle_len) {
    if (needle_len == 0 || hay_len < needle_len) return NULL;
    for (size_t i = 0; i + needle_len <= hay_len; i++) {
        if (memcmp(haystack + i, needle, needle_len) == 0) {
            return haystack + i;
        }
    }
    return NULL;
}

static void lower_copy(char *dst, size_t cap, const char *src, size_t len) {
    size_t n = len < cap - 1 ? len : cap - 1;
    for (size_t i = 0; i < n; i++) {
        dst[i] = (char)tolower((unsigned char)src[i]);
    }
    dst[n] = '\0';
}

static void handle_connection(int fd) {
    const size_t max_body = 2 * 1024 * 1024;
    size_t cap = 16384;
    size_t len = 0;
    char *buffer = xmalloc(cap);
    char *header_end = NULL;

    for (;;) {
        if (len > 64 * 1024 && !header_end) {
            http_respond(fd, 431, "text/plain; charset=utf-8",
                         "request headers too large\n", 27, NULL);
            free(buffer);
            return;
        }
        if (len + 4096 > cap) {
            if (cap >= 4 * 1024 * 1024) {
                http_respond(fd, 413, "text/plain; charset=utf-8",
                             "request body too large\n", 24, NULL);
                free(buffer);
                return;
            }
            cap *= 2;
            buffer = xrealloc(buffer, cap);
        }
        ssize_t n = recv(fd, buffer + len, cap - len, 0);
        if (n <= 0) break;
        len += (size_t)n;
        header_end = find_bytes(buffer, len, "\r\n\r\n", 4);
        if (header_end) break;
    }
    if (!header_end) {
        http_respond(fd, 400, "text/plain; charset=utf-8", "bad request\n",
                     12, NULL);
        free(buffer);
        return;
    }

    size_t header_len = (size_t)(header_end - buffer);
    size_t body_start = header_len + 4;
    char *head = xmalloc(header_len + 1);
    memcpy(head, buffer, header_len);
    head[header_len] = '\0';

    char method[16] = {0};
    char target[2048] = {0};
    char version[32] = {0};
    if (sscanf(head, "%15s %2047s %31s", method, target, version) != 3) {
        http_respond(fd, 400, "text/plain; charset=utf-8", "bad request\n",
                     12, NULL);
        free(head);
        free(buffer);
        return;
    }
    char *path = target;
    char *query = strchr(path, '?');
    if (query) *query = '\0';

    size_t content_length = 0;
    bool expect_continue = false;
    char *save = NULL;
    for (char *line = strtok_r(head, "\r\n", &save); line;
         line = strtok_r(NULL, "\r\n", &save)) {
        if (line == head) continue;
        char *colon = strchr(line, ':');
        if (!colon) continue;
        *colon = '\0';
        char key[64];
        lower_copy(key, sizeof(key), line, strlen(line));
        char *value = colon + 1;
        while (*value == ' ' || *value == '\t') value++;
        if (strcmp(key, "content-length") == 0) {
            char *end = NULL;
            unsigned long long parsed = strtoull(value, &end, 10);
            while (end && (*end == ' ' || *end == '\t' || *end == '\r')) end++;
            if (!end || *end != '\0') {
                http_respond(fd, 400, "text/plain; charset=utf-8",
                             "bad request\n", 12, NULL);
                free(head);
                free(buffer);
                return;
            }
            if (parsed > max_body) {
                http_respond(fd, 413, "text/plain; charset=utf-8",
                             "request body too large\n", 24, NULL);
                free(head);
                free(buffer);
                return;
            }
            content_length = (size_t)parsed;
        } else if (strcmp(key, "expect") == 0 &&
                   strcasecmp(value, "100-continue") == 0) {
            expect_continue = true;
        }
    }

    if (expect_continue && len == body_start) {
        (void)send_all(fd, "HTTP/1.1 100 Continue\r\n\r\n", 25);
    }

    while (len - (body_start < len ? body_start : len) < content_length) {
        if (body_start + content_length > cap) {
            cap = body_start + content_length + 1;
            buffer = xrealloc(buffer, cap);
        }
        ssize_t n = recv(fd, buffer + len, cap - len, 0);
        if (n <= 0) break;
        len += (size_t)n;
    }
    if (len < body_start + content_length) {
        http_respond(fd, 400, "text/plain; charset=utf-8", "bad request\n",
                     12, NULL);
        free(head);
        free(buffer);
        return;
    }

    char *body = buffer + body_start;
    size_t body_len = content_length;

    if (strcmp(method, "GET") == 0 && strcmp(path, "/") == 0) {
        const char *text =
            "Ember TUI browser\n\n"
            "TUI browser: run ./ember ui\n"
            "Interactive terminal browser (C11, no HTML/JS/CSS).\n";
        http_respond(fd, 200, "text/plain; charset=utf-8", text, strlen(text),
                     NULL);
    } else if (strcmp(method, "GET") == 0 &&
               strcmp(path, "/api/health") == 0) {
        http_respond(fd, 200, "text/plain; charset=utf-8", "ok\n", 3, NULL);
    } else if (strcmp(method, "GET") == 0 &&
               strcmp(path, "/api/ui") == 0) {
        http_respond(fd, 200, "text/plain; charset=utf-8", UI_CONTRACT,
                     strlen(UI_CONTRACT), "X-Ui-Lang: c-ansi\r\n");
    } else if (strcmp(method, "GET") == 0 &&
               strcmp(path, "/api/meta") == 0) {
        const char *meta =
            "{\"name\":\"Ember\",\"binary\":\"ember\",\"port\":8132,"
            "\"extension\":\".emb\",\"ui\":\"c-ansi\",\"mode\":\"tui\","
            "\"engine\":\"c11\"}";
        http_respond(fd, 200, "application/json; charset=utf-8", meta,
                     strlen(meta), NULL);
    } else if (strcmp(method, "POST") == 0 &&
               strcmp(path, "/api/run") == 0) {
        Arena arena;
        arena_init(&arena);
        Buf out;
        buf_init(&out);
        EmberError err = {0};
        bool ok = run_source(&arena, body, body_len, &out, &err);
        if (!ok) {
            Buf appended;
            buf_init(&appended);
            if (out.len) buf_put(&appended, out.data, out.len);
            err_render(&err, &appended);
            buf_putc(&appended, '\n');
            http_respond(fd, 200, "text/plain; charset=utf-8",
                         appended.data ? appended.data : "", appended.len,
                         "X-Lang-Status: error\r\n");
            buf_free(&appended);
        } else {
            http_respond(fd, 200, "text/plain; charset=utf-8",
                         out.data ? out.data : "", out.len,
                         "X-Lang-Status: ok\r\n");
        }
        buf_free(&out);
        arena_free(&arena);
    } else {
        http_respond(fd, 404, "text/plain; charset=utf-8", "not found\n", 10,
                     NULL);
    }

    free(head);
    free(buffer);
}

static int serve_http(void) {
    signal(SIGPIPE, SIG_IGN);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        fprintf(stderr, "Ember error: cannot create socket: %s\n",
                strerror(errno));
        return 2;
    }
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(EMBER_PORT);
    addr.sin_addr.s_addr = htonl(0x7f000001U);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "Ember error: cannot bind 127.0.0.1:%d: %s\n",
                EMBER_PORT, strerror(errno));
        close(fd);
        return 2;
    }
    if (listen(fd, 16) != 0) {
        fprintf(stderr, "Ember error: cannot listen: %s\n", strerror(errno));
        close(fd);
        return 2;
    }
    printf("http://127.0.0.1:%d/\n", EMBER_PORT);
    fflush(stdout);
    for (;;) {
        int client = accept(fd, NULL, NULL);
        if (client < 0) {
            if (errno == EINTR) continue;
            break;
        }
        struct timeval tv = {15, 0};
        (void)setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        (void)setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        handle_connection(client);
        close(client);
    }
    close(fd);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Command line                                                              */
/* ------------------------------------------------------------------------- */

static int run_text_program(const char *source, size_t len) {
    Arena arena;
    arena_init(&arena);
    Buf output;
    buf_init(&output);
    EmberError err = {0};
    bool ok = run_source(&arena, source, len, &output, &err);
    if (output.len) {
        (void)fwrite(output.data, 1, output.len, stdout);
        (void)fflush(stdout);
    }
    if (!ok) {
        Buf rendered;
        buf_init(&rendered);
        err_render(&err, &rendered);
        (void)fprintf(stderr, "%s\n", rendered.data ? rendered.data : "");
        buf_free(&rendered);
    }
    buf_free(&output);
    arena_free(&arena);
    return ok ? 0 : 1;
}

static char *read_file_bytes(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    Buf src;
    buf_init(&src);
    char chunk[8192];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        buf_put(&src, chunk, n);
    }
    if (ferror(f)) {
        fclose(f);
        buf_free(&src);
        return NULL;
    }
    fclose(f);
    if (!src.data) buf_put(&src, "", 0);
    *out_len = src.len;
    return buf_steal(&src);
}

static int run_file(const char *path) {
    size_t len = 0;
    char *source = read_file_bytes(path, &len);
    if (!source) {
        (void)fprintf(stderr, "Ember error: cannot read `%s`: %s\n", path,
                      strerror(errno));
        return 2;
    }
    int code = run_text_program(source, len);
    free(source);
    return code;
}

/* ------------------------------------------------------------------------- */
/* Interactive REPL                                                          */
/* ------------------------------------------------------------------------- */

typedef struct {
    Arena arena;
    Env *root;
    Env *current;
    Buf pending;
    int tty;
} Repl;

static void repl_clear_pending(Repl *r) {
    r->pending.len = 0;
    if (r->pending.data) r->pending.data[0] = '\0';
}

static void repl_start(Repl *r) {
    memset(r, 0, sizeof(*r));
    arena_init(&r->arena);
    r->root = root_env(&r->arena);
    r->current = r->root;
    buf_init(&r->pending);
    r->tty = isatty(STDIN_FILENO) != 0;
    if (g_scene_name) {
        free(g_scene_name);
        g_scene_name = NULL;
    }
}

static void repl_restart(Repl *r) {
    arena_free(&r->arena);
    buf_free(&r->pending);
    repl_start(r);
}

/* A parse error that only complains about the end of the input means the user
 * is still typing a multi-line construct; keep the buffer and ask for more. */
static int repl_error_is_incomplete(const EmberError *err) {
    return strstr(err->msg, "found end of input") != NULL ||
           strstr(err->msg, "unterminated") != NULL;
}

static void repl_print_error(const EmberError *err) {
    Buf rendered;
    buf_init(&rendered);
    err_render(err, &rendered);
    if (rendered.len) {
        (void)fprintf(stderr, "%s\n", rendered.data);
    }
    buf_free(&rendered);
    (void)fflush(stderr);
}

/* Returns 1 when the pending buffer was consumed (success or error), 0 when
 * the input is incomplete. */
static int repl_eval_pending(Repl *r, int force) {
    if (r->pending.len == 0) return 1;
    EmberError err = {0};
    Program program = {0};
    if (!parse_source(&r->arena, r->pending.data, r->pending.len, &program,
                      &err)) {
        if (!force && repl_error_is_incomplete(&err)) return 0;
        repl_print_error(&err);
        repl_clear_pending(r);
        return 1;
    }

    Buf out;
    buf_init(&out);
    bool ok = eval_program(&r->arena, r->root, &r->current, &program, &out, &err,
                           1);
    if (out.len) {
        (void)fwrite(out.data, 1, out.len, stdout);
        (void)fflush(stdout);
    }
    buf_free(&out);
    if (!ok) repl_print_error(&err);
    repl_clear_pending(r);
    return 1;
}

static int repl_load(Repl *r, const char *path) {
    size_t len = 0;
    char *source = read_file_bytes(path, &len);
    if (!source) {
        (void)fprintf(stderr, "Ember error: cannot read `%s`: %s\n", path,
                      strerror(errno));
        return 0;
    }
    EmberError err = {0};
    Program program = {0};
    bool ok = parse_source(&r->arena, source, len, &program, &err);
    if (ok) {
        Buf out;
        buf_init(&out);
        ok = eval_program(&r->arena, r->root, &r->current, &program, &out, &err,
                          0);
        if (out.len) {
            (void)fwrite(out.data, 1, out.len, stdout);
            (void)fflush(stdout);
        }
        buf_free(&out);
    }
    free(source);
    if (!ok) {
        repl_print_error(&err);
        return 0;
    }
    return 1;
}

static void repl_print_env(Repl *r) {
    const char *seen[512];
    size_t seen_count = 0;
    int printed = 0;
    for (Env *env = r->current; env; env = env->parent) {
        for (size_t i = 0; i < env->count; i++) {
            const char *name = env->vars[i].name;
            int duplicate = 0;
            for (size_t k = 0; k < seen_count; k++) {
                if (strcmp(seen[k], name) == 0) {
                    duplicate = 1;
                    break;
                }
            }
            if (duplicate) continue;
            if (seen_count < sizeof(seen) / sizeof(seen[0])) {
                seen[seen_count++] = name;
            }
            if (printed) fputc(' ', stdout);
            fputs(name, stdout);
            printed = 1;
        }
    }
    fputc('\n', stdout);
    (void)fflush(stdout);
}

static void repl_help(void) {
    puts("命令:");
    puts("  :help            显示本帮助");
    puts("  :load <文件>     在当前环境载入一个 .emb 源文件");
    puts("  :env             列出当前可见的名字");
    puts("  :reset           清空本会话的定义，重新开始");
    puts("  :quit            退出（Ctrl-D 也可以）");
    puts("");
    puts("直接输入 Ember 表达式或 束縛 定义；未完成的多行输入会自动续行。");
    puts("空行会强制结束当前多行输入。");
}

static int run_repl(void) {
    Repl repl;
    repl_start(&repl);
    if (repl.tty) {
        puts("Ember 1.0 交互式解释器");
        puts("输入表达式或 `束縛` 定义；:help 查看命令，Ctrl-D 退出。");
    }

    char *line = NULL;
    size_t cap = 0;
    for (;;) {
        if (repl.tty) {
            fputs(repl.pending.len ? "   ...> " : "ember> ", stdout);
            (void)fflush(stdout);
        }
        ssize_t n = getline(&line, &cap, stdin);
        if (n < 0) {
            if (repl.pending.len) {
                if (!repl.tty) fputc('\n', stdout);
                (void)repl_eval_pending(&repl, 1);
            }
            break;
        }
        char *text = line;
        while (*text == ' ' || *text == '\t') text++;
        char *end = text + strlen(text);
        while (end > text && (end[-1] == '\n' || end[-1] == '\r' ||
                              end[-1] == ' ' || end[-1] == '\t')) {
            *--end = '\0';
        }

        if (repl.pending.len == 0 && text[0] == ':') {
            char *cmd = text + 1;
            while (*cmd == ' ') cmd++;
            if (strcmp(cmd, "q") == 0 || strcmp(cmd, "quit") == 0 ||
                strcmp(cmd, "終了") == 0 || strcmp(cmd, "退出") == 0) {
                break;
            }
            if (strcmp(cmd, "h") == 0 || strcmp(cmd, "help") == 0 ||
                strcmp(cmd, "ヘルプ") == 0) {
                repl_help();
                continue;
            }
            if (strcmp(cmd, "env") == 0 || strcmp(cmd, "環境") == 0) {
                repl_print_env(&repl);
                continue;
            }
            if (strcmp(cmd, "reset") == 0 || strcmp(cmd, "リセット") == 0) {
                repl_restart(&repl);
                if (repl.tty) puts("已重置。");
                continue;
            }
            if (strncmp(cmd, "load ", 5) == 0 || strncmp(cmd, "読込 ", 7) == 0) {
                const char *path = cmd + (cmd[0] == 'l' ? 5 : 7);
                while (*path == ' ') path++;
                if (*path == '\0') {
                    fputs("用法: :load <文件>\n", stderr);
                } else if (repl_load(&repl, path)) {
                    if (repl.tty) printf("已载入 %s\n", path);
                }
                continue;
            }
            (void)fprintf(stderr, "未知命令 `:%s`；:help 查看命令\n", cmd);
            continue;
        }

        if (*text == '\0') {
            if (repl.pending.len) (void)repl_eval_pending(&repl, 1);
            continue;
        }
        buf_puts(&repl.pending, text);
        buf_putc(&repl.pending, '\n');
        (void)repl_eval_pending(&repl, 0);
    }
    free(line);
    if (repl.tty) puts("");
    buf_free(&repl.pending);
    arena_free(&repl.arena);
    if (g_scene_name) {
        free(g_scene_name);
        g_scene_name = NULL;
    }
    return 0;
}


#if defined(__APPLE__)
static char g_exe_dir[PATH_MAX];
static int g_in_bundle = 0;

/* Locate the executable without changing the working directory.  The CLI
 * resolves relative paths against the directory the user launched it from;
 * only a double-clicked binary or a .app bundle needs to relocate itself. */
static void init_executable_paths(void) {
    char raw[PATH_MAX];
    uint32_t size = sizeof(raw);
    if (_NSGetExecutablePath(raw, &size) != 0) return;
    char exe[PATH_MAX];
    if (!realpath(raw, exe)) return;
    char *slash = strrchr(exe, '/');
    if (!slash || slash == exe) return;
    *slash = '\0';
    snprintf(g_exe_dir, sizeof(g_exe_dir), "%s", exe);
    g_in_bundle = strstr(exe, ".app/Contents/MacOS") != NULL;
}

/* A bundled executable stores its program under Contents/Resources. */
static void enter_bundle_resources(void) {
    if (!g_in_bundle || g_exe_dir[0] == '\0') return;
    if (chdir(g_exe_dir) != 0) return;
    if (chdir("../Resources") != 0) return;
}




#endif

/* ------------------------------------------------------------------------- */
/* Built-in self test                                                        */
/* ------------------------------------------------------------------------- */

static int g_selftest_pass;
static int g_selftest_fail;

static void selftest_result(int ok, const char *name, const char *detail) {
    if (ok) {
        g_selftest_pass++;
        printf("PASS %s\n", name);
    } else {
        g_selftest_fail++;
        printf("FAIL %s%s%s\n", name, detail && *detail ? "  " : "",
               detail ? detail : "");
    }
}

static int selftest_eval(const char *name, const char *source,
                         const char *want) {
    Arena arena;
    arena_init(&arena);
    Buf out;
    buf_init(&out);
    EmberError err = {0};
    bool ok = run_source(&arena, source, strlen(source), &out, &err);
    bool match = ok && out.len == strlen(want) &&
                 memcmp(out.data ? out.data : "", want, out.len) == 0;
    char detail[512];
    detail[0] = '\0';
    if (!match) {
        if (!ok) {
            snprintf(detail, sizeof(detail), "error: %s", err.msg);
        } else {
            snprintf(detail, sizeof(detail), "got: %.*s",
                     (int)(out.len > 200 ? 200 : out.len),
                     out.data ? out.data : "");
        }
    }
    selftest_result(match, name, detail);
    buf_free(&out);
    arena_free(&arena);
    return match;
}

static int selftest_error(const char *name, const char *source,
                          const char *needle) {
    Arena arena;
    arena_init(&arena);
    Buf out;
    buf_init(&out);
    EmberError err = {0};
    bool ok = run_source(&arena, source, strlen(source), &out, &err);
    bool match = !ok && strstr(err.msg, needle) != NULL;
    char detail[512];
    detail[0] = '\0';
    if (!match) {
        snprintf(detail, sizeof(detail), "expected error `%s`, got `%s`",
                 needle, ok ? "success" : err.msg);
    }
    selftest_result(match, name, detail);
    buf_free(&out);
    arena_free(&arena);
    return match;
}

static char *selftest_temp_dir(void) {
    static int counter;
    char path[PATH_MAX];
    for (int i = 0; i < 100; i++) {
        snprintf(path, sizeof(path), "/tmp/ember-selftest-%ld-%d",
                 (long)getpid(), counter++);
        if (mkdir(path, 0700) == 0) return xstrdup(path);
    }
    return NULL;
}

static int selftest_copy_file(const char *src, const char *dst) {
    size_t len = 0;
    char *data = read_file_bytes(src, &len);
    if (!data) return 0;
    FILE *f = fopen(dst, "wb");
    if (!f) {
        free(data);
        return 0;
    }
    bool ok = len == 0 || fwrite(data, 1, len, f) == len;
    if (fclose(f) != 0) ok = 0;
    free(data);
    return ok;
}

static void selftest_float_file(const char *dir) {
    char path[PATH_MAX];
    char source[PATH_MAX + 128];
    snprintf(path, sizeof(path), "%s/float.emb", dir);
    snprintf(source, sizeof(source),
             "保存 ((10.0 ** 20)) \"%s\"", path);
    Arena arena;
    arena_init(&arena);
    Buf out;
    buf_init(&out);
    EmberError err = {0};
    bool ok = run_source(&arena, source, strlen(source), &out, &err);
    selftest_result(ok, "selftest: save large float", ok ? "" : err.msg);
    buf_free(&out);
    arena_free(&arena);

    size_t len = 0;
    char *saved = read_file_bytes(path, &len);
    bool has_fixed = saved && strstr(saved, "100000000000000000000.0") != NULL;
    selftest_result(has_fixed, "selftest: float is fixed-point", "");
    free(saved);

    snprintf(source, sizeof(source),
             "表示 (文字列 (読込 \"%s\"))", path);
    selftest_eval("selftest: load large float", source,
                  "100000000000000000000\n");
    (void)unlink(path);
}

#if defined(__APPLE__)
static void selftest_pages(void) {
    char previous[PATH_MAX];
    if (!getcwd(previous, sizeof(previous))) previous[0] = '\0';

    char *dir = selftest_temp_dir();
    if (!dir) {
        selftest_result(0, "selftest: app pages", "cannot create temp dir");
        return;
    }
    char app_path[PATH_MAX];
    char state_dir[PATH_MAX];
    char shot_path[PATH_MAX];
    snprintf(app_path, sizeof(app_path), "%s/app.emb", dir);
    snprintf(state_dir, sizeof(state_dir), "%s/shuJu", dir);
    snprintf(shot_path, sizeof(shot_path), "%s/shot.png", dir);

    const char *source_app = NULL;
    char candidate[PATH_MAX];
    static const char *const APP_CANDIDATES[] = {
        "app.emb",
        "示例/狗狗生活健康助手系统/app.emb",
    };
    for (size_t c = 0; c < sizeof(APP_CANDIDATES) / sizeof(APP_CANDIDATES[0]);
         c++) {
        if (access(APP_CANDIDATES[c], R_OK) == 0) {
            source_app = APP_CANDIDATES[c];
            break;
        }
    }
#if defined(__APPLE__)
    if (!source_app && g_exe_dir[0] != '\0') {
        snprintf(candidate, sizeof(candidate), "%s/app.emb", g_exe_dir);
        if (access(candidate, R_OK) == 0) source_app = candidate;
        if (!source_app) {
            snprintf(candidate, sizeof(candidate),
                     "%s/../../../示例/狗狗生活健康助手系统/app.emb",
                     g_exe_dir);
            if (access(candidate, R_OK) == 0) source_app = candidate;
        }
    }
#endif
    if (!source_app) {
        printf("SKIP selftest: app pages (app.emb not found)\n");
        if (previous[0]) (void)chdir(previous);
        (void)unlink(app_path);
        (void)rmdir(state_dir);
        (void)rmdir(dir);
        free(dir);
        return;
    }
    int copied = selftest_copy_file(source_app, app_path);
    if (!copied || mkdir(state_dir, 0755) != 0) {
        selftest_result(0, "selftest: app pages", "cannot stage app.emb");
        if (previous[0]) (void)chdir(previous);
        (void)unlink(app_path);
        (void)rmdir(state_dir);
        (void)rmdir(dir);
        free(dir);
        return;
    }
    if (chdir(dir) != 0) {
        selftest_result(0, "selftest: app pages", "cannot enter temp dir");
        if (previous[0]) (void)chdir(previous);
        return;
    }

    BrApp app;
    if (!br_app_init(&app, "app.emb")) {
        char detail[512];
        snprintf(detail, sizeof(detail), "%s", app.error);
        selftest_result(0, "selftest: app init", detail);
    } else {
        static const char *const titles[] = {
            "首页总览", "狗狗档案", "日常喂养", "体重曲线", "健康日记",
            "疫苗免疫", "驱虫记录", "用药管理", "运动打卡", "美容护理",
            "训练计划", "日程提醒", "食物安全", "疾病百科", "成长相册",
            "花费账本", "就医记录", "健康报告", "数据管理", "账号设置",
            "账号总览",
        };
        for (size_t i = 0; i < sizeof(titles) / sizeof(titles[0]); i++) {
            Value *cmd = br_make_cmd(&app, "頁", (long)i);
            br_dispatch(&app, cmd);
            Buf dump;
            buf_init(&dump);
            br_dump_app(&app, &dump, 96);
            bool found = dump.data && strstr(dump.data, titles[i]) != NULL;
            char name[128];
            snprintf(name, sizeof(name), "selftest: page %02zu %s", i,
                     titles[i]);
            char detail[256];
            detail[0] = '\0';
            if (!found) snprintf(detail, sizeof(detail), "title missing in dump");
            selftest_result(found, name, detail);
            buf_free(&dump);
        }

        Value *cmd = br_make_cmd(&app, "頁", 3);
        br_dispatch(&app, cmd);
        int shot_ok = br_shot(&app, shot_path, 1180, 790, 2.0f) == 0;
        unsigned char header[24];
        memset(header, 0, sizeof(header));
        FILE *f = fopen(shot_path, "rb");
        size_t got = f ? fread(header, 1, sizeof(header), f) : 0;
        if (f) fclose(f);
        unsigned width = 0, height = 0;
        if (got == sizeof(header)) {
            width = ((unsigned)header[16] << 24) | ((unsigned)header[17] << 16) |
                    ((unsigned)header[18] << 8) | header[19];
            height = ((unsigned)header[20] << 24) | ((unsigned)header[21] << 16) |
                     ((unsigned)header[22] << 8) | header[23];
        }
        bool png_ok = shot_ok && got == sizeof(header) &&
                      header[0] == 0x89 && header[1] == 'P' &&
                      header[2] == 'N' && header[3] == 'G' &&
                      width == 2360 && height == 1580;
        selftest_result(png_ok, "selftest: png 2360x1580", "");

        arena_free(&app.arena);
        free(app.last_hits);
        g_source_env = NULL;
    }

    if (previous[0]) (void)chdir(previous);
    char state_file[PATH_MAX];
    snprintf(state_file, sizeof(state_file), "%s/狗狗状態.emb", state_dir);
    (void)unlink(state_file);
    (void)unlink(shot_path);
    (void)unlink(app_path);
    (void)rmdir(state_dir);
    (void)rmdir(dir);
    free(dir);
}
#endif

static int run_selftest(void) {
    g_selftest_pass = 0;
    g_selftest_fail = 0;

    selftest_eval("selftest: precedence",
                  "表示 (文字列 (1 + 2 * 3))", "7\n");
    selftest_eval("selftest: power right assoc",
                  "表示 (文字列 (2 ** 3 ** 2))", "512\n");
    selftest_eval("selftest: unary before power",
                  "表示 (文字列 (-2 ** 2))", "4\n");
    selftest_eval("selftest: closure",
                  "表示 (文字列 ((関数 x -> x * x) 9))", "81\n");
    selftest_eval("selftest: unicode length",
                  "表示 (文字列 (長さ \"日本語\"))", "3\n");
    selftest_eval("selftest: unicode reverse",
                  "表示 (文字列 (逆順 \"日本語\"))", "語本日\n");
    selftest_eval("selftest: list trailing comma",
                  "表示 (文字列 [1, 2,])", "[1, 2]\n");
    selftest_eval("selftest: list pattern trailing comma",
                  "表示 (文字列 (一致 [1,] 対象 | [x,] -> x | _ -> 0))", "1\n");
    selftest_eval("selftest: exact int compare",
                  "表示 (文字列 (9007199254740992 < 9007199254740993))", "真\n");
    selftest_eval("selftest: exact int/float compare",
                  "表示 (文字列 (1 < 2.5))", "真\n");
    selftest_eval("selftest: int/float equality",
                  "表示 (文字列 (2 = 2.0))", "真\n");
    selftest_eval("selftest: fold left",
                  "表示 (文字列 (畳込 (関数 a x -> a + x) 0 [1, 2, 3]))", "6\n");
    selftest_eval("selftest: floor",
                  "表示 (文字列 (床 2.9))", "2\n");
    selftest_eval("selftest: round half away",
                  "表示 (文字列 (丸 (-2.5)))", "-3\n");
    selftest_eval("selftest: float string exponent",
                  "表示 (文字列 (小数 \"1e3\"))", "1000.0\n");
    selftest_eval("selftest: int string trim",
                  "表示 (文字列 (整数 \"  42  \"))", "42\n");
    selftest_eval("selftest: truthiness",
                  "表示 (文字列 (選別 (関数 x -> x) [真, 偽, 0]))",
                  "[真, 0]\n");
    selftest_eval("selftest: direct plain scene lookup",
                  "束縛 画面 状態 = (0, 頁 \"p\" \"\" [])\n"
                  "表示 (文字列 (一致 頁 \"p\" \"\" [] 対象 | _ -> \"ok\"))",
                  "ok\n");

    selftest_error("selftest: div by zero",
                   "表示 (文字列 (1 / 0))", "division by zero");
    selftest_error("selftest: unbound",
                   "表示 (幽霊)", "unbound variable");
    selftest_error("selftest: int range",
                   "表示 (文字列 (整数 ((10.0 ** 19))))", "out of int range");
    selftest_error("selftest: round range",
                   "表示 (文字列 (丸 ((10.0 ** 19))))", "out of int range");
    selftest_error("selftest: floor range",
                   "表示 (文字列 (床 ((10.0 ** 19))))", "out of int range");
    selftest_error("selftest: range limit",
                   "表示 (文字列 (範囲 0 2000000))", "limited to 1000000");
    selftest_error("selftest: guard false",
                   "表示 (一致 1 対象 | x 但し 偽 -> 1)",
                   "non-exhaustive match");

    char *dir = selftest_temp_dir();
    if (dir) {
        selftest_float_file(dir);
        (void)rmdir(dir);
        free(dir);
    } else {
        selftest_result(0, "selftest: float save", "mkdtemp failed");
    }

#if defined(__APPLE__)
    {
        char *a1[] = {"--dump", "prog.emb"};
        char *a2[] = {"--width", "60", "--dump", "prog.emb"};
        char *a3[] = {"--dump", "--page", "3"};
        char *a4[] = {"--width=60", "--dump", "prog.emb"};
        const char *p1 = br_program_path(2, a1);
        const char *p2 = br_program_path(4, a2);
        const char *p3 = br_program_path(3, a3);
        const char *p4 = br_program_path(3, a4);
        selftest_result(p1 && strcmp(p1, "prog.emb") == 0,
                        "selftest: --dump keeps its path", "");
        selftest_result(p2 && strcmp(p2, "prog.emb") == 0,
                        "selftest: --width consumes only its value", "");
        selftest_result(p3 == NULL, "selftest: no program path", "");
        selftest_result(p4 && strcmp(p4, "prog.emb") == 0,
                        "selftest: --width=value keeps its path", "");
        char *f1[] = {"--width=60"};
        selftest_result(br_has_flag(1, f1, "--width"),
                        "selftest: --width=value is a flag", "");
    }
    selftest_pages();
#endif

    printf("\n%d passed, %d failed\n", g_selftest_pass, g_selftest_fail);
    return g_selftest_fail == 0 ? 0 : 1;
}

static void usage(void) {
    puts("Ember 1.0 — declarative domain + UI description language");
    puts("");
    puts("usage:");
    puts("  ember                  无参启动交互式解释器 REPL");
    puts("  ember repl             同上（显式进入 REPL）");
    puts("  ember browser [file]   用自绘浏览器运行 Ember 界面程序");
    puts("  ember browser --dump [file]          输出一帧文本界面");
    puts("  ember browser --shot out.png [file]  输出一帧 PNG");
    puts("  ember browser --page N [file]        向 操作 发送 [\"頁\", N]");
    puts("  ember ui               interactive ANSI terminal browser");
    puts("  ember ui --dump        print one plain-text frame");
    puts("  ember run <file.emb>   execute a source file");
    puts("  ember eval '<source>'  execute an inline program");
    puts("  ember serve            serve the HTTP API on 127.0.0.1:8132");
    puts("  ember help             show this help");
    puts("  ember selftest         run the built-in C self test");
    puts("  ember version          显示版本");
    puts("");
    puts("repl:    输入表达式或 `束縛` 定义；:help 查看命令，Ctrl-D 退出");
    puts("browser: 单击菜单 / 滚轮 / 回车提交 / Esc 取消 / ⌘V 粘贴 / ⌘Q 退出");
    puts("documentation: README.md  语法规则.md");
}


int main(int argc, char **argv) {
    ensure_locale();
    dot_locale_only();
#if defined(__APPLE__)
    init_executable_paths();
    enter_bundle_resources();
#endif
    if (argc < 2) {
#if defined(__APPLE__)
        /* The .app bundle is the double-clickable GUI; it already chdir'ed into
         * its Resources directory. */
        if (g_in_bundle) return run_browser(0, NULL);
#endif
        /* A bare executable is the language interpreter: with no arguments it
         * opens the REPL, whether double-clicked or scripted.  The GUI has two
         * explicit entries: the .app bundle and `ember browser`. */
        return run_repl();
    }
    if (strcmp(argv[1], "browser") == 0 || strcmp(argv[1], "app") == 0) {
        return run_browser(argc - 2, argv + 2);
    }
    if (strcmp(argv[1], "repl") == 0) {
        return run_repl();
    }
    if (strcmp(argv[1], "selftest") == 0) {
        return run_selftest();
    }
    if (strcmp(argv[1], "ui") == 0) {
        return run_ui(argc - 2, argv + 2);
    }
    if (strcmp(argv[1], "eval") == 0) {
        if (argc < 3) {
            fputs("Ember error: `eval` needs a source string\n", stderr);
            return 2;
        }
        Buf src;
        buf_init(&src);
        for (int i = 2; i < argc; i++) {
            if (i > 2) buf_putc(&src, ' ');
            buf_puts(&src, argv[i]);
        }
        int code = run_text_program(src.data ? src.data : "", src.len);
        buf_free(&src);
        return code;
    }
    if (strcmp(argv[1], "run") == 0) {
        if (argc < 3) {
            fputs("Ember error: `run` needs a source file\n", stderr);
            return 2;
        }
        return run_file(argv[2]);
    }
    if (strcmp(argv[1], "serve") == 0) {
        return serve_http();
    }
    if (strcmp(argv[1], "help") == 0 || strcmp(argv[1], "--help") == 0 ||
        strcmp(argv[1], "-h") == 0) {
        usage();
        return 0;
    }
    if (strcmp(argv[1], "version") == 0 || strcmp(argv[1], "--version") == 0) {
        puts("Ember 1.0 (C11)");
        return 0;
    }
    (void)fprintf(stderr, "Ember error: unknown command `%s`\n", argv[1]);
    usage();
    return 2;
}
