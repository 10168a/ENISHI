/* =====================================================================
 *  縁 ENISHI（えにし） — 単一の自己完結インタプリタ
 *
 *  このファイル一本で「言語」も「その周辺」も全部入っている。
 *  JSON・保存・CLI・HTTP・文書木の描画まで、すべてこの言語自身のコードで書く。
 *  外から借りているのは OS のヘッダ（stdio / socket など）だけ。
 *
 *  構成（この順で読むと分かりやすい）:
 *    一、値模型「縁ノード」        値＋関係ラベル
 *    二、GX / GJ / 保存           外部との交換形式とファイル
 *    三、字句・構文・評価器        言語そのもの
 *    四、組込関数                  一語三表記
 *    五、外部との接点               ev_load / ev_eval / en_ast_json
 *    六、CLI                       meta / tokens / run / page / serve / selftest …
 *    七、対話（REPL）              行ごとに評価し、変数と手続きが残る
 *    八、HTTP サーバ                /doc/<route> と /api/<route>
 *    九、自己試験
 * ===================================================================== */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifdef _WIN32
#include <windows.h>
#endif
#ifdef _WIN32
#include <io.h>
#endif
#ifndef _WIN32
#include <unistd.h>
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#ifndef _WIN32
#include <sys/socket.h>
#endif
#ifndef _WIN32
#include <netinet/in.h>
#endif

/* ============ 一〜二、値模型と外部形式 ============ */
/* =====================================================================
 *  第二部：外部とのやりとり（この解釈器自身が持つ）
 *
 *  ここから下が提供するもの:
 *    - GX      動的バッファ
 *    - GJ      JSON 値（読み書き両方）… 言語の値ではなく、外部との交換形式
 *    - GMStore JSON ファイル保存
 *    - main()  CLI: meta / tokens / builtins / ast / run / repl / eval /
 *                   doc / page / build / serve / selftest
 *
 *  これらは「言語の外側」ではあるが、**別ファイルにはしていない**。
 *  この解釈器ひとつで完結させるため、同じ .c の中に置いてある。
 *  したがって「宿主層」「host.c」「host.h」といったファイルは存在しない。
 *
 *  言語そのもの（字句解析・構文解析・評価器・値モデル・エラー・組込関数・
 *  キーワード表）は第一部にあり、こちらも同じファイルの中。
 * ===================================================================== */
#ifdef _WIN32
#define GM_ISDIR(p) 0
#else
#endif

#define GM_WEAK __attribute__((weak))

/* ---------------------------------------------------------------- GX */
typedef struct GX { char *p; size_t n, cap; } GX;

static void gx_init(GX *g) { g->p = NULL; g->n = 0; g->cap = 0; }
static void gx_free(GX *g) { free(g->p); gx_init(g); }
static void gx_reserve(GX *g, size_t need) {
    if (g->n + need + 1 <= g->cap) return;
    size_t cap = g->cap ? g->cap : 64;
    while (cap < g->n + need + 1) cap *= 2;
    char *np = (char *)realloc(g->p, cap);
    if (!np) { fprintf(stderr, "GM: out of memory\n"); exit(9); }
    g->p = np; g->cap = cap;
}
static void gx_putn(GX *g, const char *s, size_t n) {
    gx_reserve(g, n);
    if (n) memcpy(g->p + g->n, s, n);
    g->n += n; g->p[g->n] = 0;
}
static void gx_puts(GX *g, const char *s) { if (s) gx_putn(g, s, strlen(s)); }
static void gx_putc(GX *g, char c) { gx_putn(g, &c, 1); }
static void gx_printf(GX *g, const char *fmt, ...) {
    char tmp[1024];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof tmp) { gx_putn(g, tmp, (size_t)n); return; }
    char *big = (char *)malloc((size_t)n + 1);
    if (!big) return;
    va_start(ap, fmt); vsnprintf(big, (size_t)n + 1, fmt, ap); va_end(ap);
    gx_putn(g, big, (size_t)n);
    free(big);
}
static char *gx_take(GX *g) {          /* 中身の所有権を渡す（NUL 終端保証） */
    if (!g->p) { gx_reserve(g, 0); g->p[0] = 0; }
    char *r = g->p; g->p = NULL; g->n = g->cap = 0;
    return r;
}
static const char *gx_str(GX *g) {     /* borrow 用 */
    if (!g->p) { gx_reserve(g, 0); g->p[0] = 0; }
    return g->p;
}
static void gx_clear(GX *g) { g->n = 0; if (g->p) g->p[0] = 0; }

/* ---------------------------------------------------------------- 文字列 */
static char *gm_dup(const char *s) {
    if (!s) s = "";
    size_t n = strlen(s) + 1;
    char *r = (char *)malloc(n);
    if (!r) exit(9);
    memcpy(r, s, n);
    return r;
}
static char *gm_dupn(const char *s, size_t n) {
    char *r = (char *)malloc(n + 1);
    if (!r) exit(9);
    if (n) memcpy(r, s, n);
    r[n] = 0;
    return r;
}
static void gm_zero(char *err, size_t errlen) { if (err && errlen) err[0] = 0; }
static void gm_err(char *err, size_t errlen, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
static void gm_err(char *err, size_t errlen, const char *fmt, ...) {
    if (!err || !errlen) return;
    va_list ap; va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

/* ---------------------------------------------------------------- GJ */
typedef enum { GJ_NULL = 0, GJ_BOOL, GJ_NUM, GJ_STR, GJ_ARR, GJ_OBJ } GJKind;

typedef struct GJ {
    GJKind k;
    double num;
    int b;
    char *s;          /* GJ_STR */
    struct GJ **it;   /* GJ_ARR / GJ_OBJ */
    char **key;       /* GJ_OBJ（key[i] は it[i] に対応） */
    int n, cap;
} GJ;

static GJ *gj_new(GJKind k) {
    GJ *v = (GJ *)calloc(1, sizeof(GJ));
    if (!v) exit(9);
    v->k = k;
    return v;
}
static GJ *gj_null(void) { return gj_new(GJ_NULL); }
static GJ *gj_bool(int b) { GJ *v = gj_new(GJ_BOOL); v->b = b ? 1 : 0; return v; }
static GJ *gj_num(double d) { GJ *v = gj_new(GJ_NUM); v->num = d; return v; }
static GJ *gj_str(const char *s) { GJ *v = gj_new(GJ_STR); v->s = gm_dup(s ? s : ""); return v; }
static GJ *gj_strn(const char *s, size_t n) { GJ *v = gj_new(GJ_STR); v->s = gm_dupn(s, n); return v; }
static GJ *gj_arr(void) { return gj_new(GJ_ARR); }
static GJ *gj_obj(void) { return gj_new(GJ_OBJ); }

static void gj_grow(GJ *v) {
    if (v->n < v->cap) return;
    int cap = v->cap ? v->cap * 2 : 4;
    v->it = (GJ **)realloc(v->it, sizeof(GJ *) * (size_t)cap);
    if (v->k == GJ_OBJ) v->key = (char **)realloc(v->key, sizeof(char *) * (size_t)cap);
    if (!v->it || (v->k == GJ_OBJ && !v->key)) exit(9);
    v->cap = cap;
}
static void gj_push(GJ *a, GJ *v) {
    gj_grow(a);
    a->it[a->n] = v;
    if (a->k == GJ_OBJ) a->key[a->n] = NULL;
    a->n++;
}
static void gj_free_inner(GJ *v);
static void gj_set(GJ *o, const char *k, GJ *v) {
    if (o->k != GJ_OBJ) return;
    for (int i = 0; i < o->n; i++) {
        if (o->key[i] && strcmp(o->key[i], k) == 0) {
            gj_free_inner(o->it[i]);
            o->it[i] = v;
            return;
        }
    }
    gj_grow(o);
    o->key[o->n] = gm_dup(k);
    o->it[o->n] = v;
    o->n++;
}
static void gj_free_inner(GJ *v) {
    if (!v) return;
    if (v->k == GJ_STR) free(v->s);
    for (int i = 0; i < v->n; i++) gj_free_inner(v->it[i]);
    if (v->k == GJ_OBJ) {
        for (int i = 0; i < v->n; i++) free(v->key[i]);
        free(v->key);
    }
    free(v->it);
    free(v);
}
static void gj_free(GJ *v) { gj_free_inner(v); }

static GJ *gj_get(const GJ *o, const char *k) {
    if (!o || o->k != GJ_OBJ) return NULL;
    for (int i = 0; i < o->n; i++)
        if (o->key[i] && strcmp(o->key[i], k) == 0) return o->it[i];
    return NULL;
}
static const char *gj_gets(const GJ *o, const char *k, const char *dflt) {
    GJ *v = gj_get(o, k);
    if (!v) return dflt;
    if (v->k == GJ_STR) return v->s;
    return dflt;
}
static int gj_getb(const GJ *o, const char *k, int dflt) {
    GJ *v = gj_get(o, k);
    if (!v) return dflt;
    if (v->k == GJ_BOOL) return v->b;
    if (v->k == GJ_NUM) return v->num != 0;
    if (v->k == GJ_STR) return (v->s[0] && strcmp(v->s, "0") != 0);
    return dflt;
}
static double gj_getn(const GJ *o, const char *k, double dflt) {
    GJ *v = gj_get(o, k);
    if (!v) return dflt;
    if (v->k == GJ_NUM) return v->num;
    if (v->k == GJ_BOOL) return v->b;
    if (v->k == GJ_STR) return atof(v->s);
    return dflt;
}
static int gj_len(const GJ *v) { return v ? v->n : 0; }
static GJ *gj_at(const GJ *a, int i) { return (a && i >= 0 && i < a->n) ? a->it[i] : NULL; }

/* JSON 出力 */
static void gj_dump(GX *o, const GJ *v);
static void gj_dump_str(GX *o, const char *s) {
    gx_putc(o, '"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
            case '"':  gx_puts(o, "\\\""); break;
            case '\\': gx_puts(o, "\\\\"); break;
            case '\n': gx_puts(o, "\\n"); break;
            case '\r': gx_puts(o, "\\r"); break;
            case '\t': gx_puts(o, "\\t"); break;
            case '\b': gx_puts(o, "\\b"); break;
            case '\f': gx_puts(o, "\\f"); break;
            default:
                if (*p < 0x20) gx_printf(o, "\\u%04x", *p);
                else gx_putc(o, (char)*p);
        }
    }
    gx_putc(o, '"');
}
static void gj_dump_num(GX *o, double d) {
    if (d != d) { gx_puts(o, "null"); return; }
    if (d == floor(d) && fabs(d) < 1e15) gx_printf(o, "%.0f", d);
    else gx_printf(o, "%.17g", d);
}
static void gj_dump(GX *o, const GJ *v) {
    if (!v) { gx_puts(o, "null"); return; }
    switch (v->k) {
        case GJ_NULL: gx_puts(o, "null"); break;
        case GJ_BOOL: gx_puts(o, v->b ? "true" : "false"); break;
        case GJ_NUM:  gj_dump_num(o, v->num); break;
        case GJ_STR:  gj_dump_str(o, v->s); break;
        case GJ_ARR:
            gx_putc(o, '[');
            for (int i = 0; i < v->n; i++) { if (i) gx_putc(o, ','); gj_dump(o, v->it[i]); }
            gx_putc(o, ']');
            break;
        case GJ_OBJ:
            gx_putc(o, '{');
            for (int i = 0; i < v->n; i++) {
                if (i) gx_putc(o, ',');
                gj_dump_str(o, v->key[i] ? v->key[i] : "");
                gx_putc(o, ':');
                gj_dump(o, v->it[i]);
            }
            gx_putc(o, '}');
            break;
    }
}
static char *gj_to_string(const GJ *v) { GX g; gx_init(&g); gj_dump(&g, v); return gx_take(&g); }

/* JSON 入力 -------------------------------------------------------- */
typedef struct { const char *s; size_t i, n; char err[160]; int bad; } GJP;

static void gjp_ws(GJP *p) {
    while (p->i < p->n) {
        char c = p->s[p->i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') p->i++;
        else break;
    }
}
static int gjp_hex4(GJP *p, unsigned *out) {
    unsigned v = 0;
    for (int k = 0; k < 4; k++) {
        if (p->i >= p->n) return 0;
        char c = p->s[p->i++];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return 0;
    }
    *out = v;
    return 1;
}
static void gjp_utf8(GX *o, unsigned cp) {
    if (cp < 0x80) gx_putc(o, (char)cp);
    else if (cp < 0x800) {
        gx_putc(o, (char)(0xC0 | (cp >> 6)));
        gx_putc(o, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        gx_putc(o, (char)(0xE0 | (cp >> 12)));
        gx_putc(o, (char)(0x80 | ((cp >> 6) & 0x3F)));
        gx_putc(o, (char)(0x80 | (cp & 0x3F)));
    } else {
        gx_putc(o, (char)(0xF0 | (cp >> 18)));
        gx_putc(o, (char)(0x80 | ((cp >> 12) & 0x3F)));
        gx_putc(o, (char)(0x80 | ((cp >> 6) & 0x3F)));
        gx_putc(o, (char)(0x80 | (cp & 0x3F)));
    }
}
static GJ *gjp_value(GJP *p);

static GJ *gjp_string(GJP *p) {
    if (p->s[p->i] != '"') { p->bad = 1; return gj_null(); }
    p->i++;
    GX o; gx_init(&o);
    while (p->i < p->n) {
        char c = p->s[p->i++];
        if (c == '"') { GJ *v = gj_strn(gx_str(&o), o.n); gx_free(&o); return v; }
        if (c == '\\') {
            if (p->i >= p->n) break;
            char e = p->s[p->i++];
            switch (e) {
                case '"': gx_putc(&o, '"'); break;
                case '\\': gx_putc(&o, '\\'); break;
                case '/': gx_putc(&o, '/'); break;
                case 'b': gx_putc(&o, '\b'); break;
                case 'f': gx_putc(&o, '\f'); break;
                case 'n': gx_putc(&o, '\n'); break;
                case 'r': gx_putc(&o, '\r'); break;
                case 't': gx_putc(&o, '\t'); break;
                case 'u': {
                    unsigned cp;
                    if (!gjp_hex4(p, &cp)) { p->bad = 1; break; }
                    if (cp >= 0xD800 && cp <= 0xDBFF && p->i + 1 < p->n &&
                        p->s[p->i] == '\\' && p->s[p->i + 1] == 'u') {
                        size_t save = p->i;
                        p->i += 2;
                        unsigned lo;
                        if (gjp_hex4(p, &lo) && lo >= 0xDC00 && lo <= 0xDFFF)
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        else p->i = save;
                    }
                    gjp_utf8(&o, cp);
                    break;
                }
                default: p->bad = 1; gx_putc(&o, e);
            }
        } else gx_putc(&o, c);
    }
    gx_free(&o);
    p->bad = 1;
    return gj_null();
}
static GJ *gjp_number(GJP *p) {
    size_t start = p->i;
    if (p->i < p->n && (p->s[p->i] == '-' || p->s[p->i] == '+')) p->i++;
    while (p->i < p->n && (isdigit((unsigned char)p->s[p->i]) || p->s[p->i] == '.' ||
                           p->s[p->i] == 'e' || p->s[p->i] == 'E' ||
                           p->s[p->i] == '-' || p->s[p->i] == '+')) p->i++;
    char buf[64];
    size_t len = p->i - start;
    if (len >= sizeof buf) len = sizeof buf - 1;
    memcpy(buf, p->s + start, len);
    buf[len] = 0;
    return gj_num(atof(buf));
}
static GJ *gjp_value(GJP *p) {
    gjp_ws(p);
    if (p->i >= p->n) { p->bad = 1; return gj_null(); }
    char c = p->s[p->i];
    if (c == '{') {
        p->i++;
        GJ *o = gj_obj();
        gjp_ws(p);
        if (p->i < p->n && p->s[p->i] == '}') { p->i++; return o; }
        for (;;) {
            gjp_ws(p);
            if (p->i >= p->n) { p->bad = 1; break; }
            if (p->s[p->i] != '"') { p->bad = 1; break; }
            GJ *k = gjp_string(p);
            gjp_ws(p);
            if (p->i >= p->n || p->s[p->i] != ':') { p->bad = 1; gj_free(k); break; }
            p->i++;
            GJ *v = gjp_value(p);
            if (p->bad) { gj_free(k); gj_free(v); break; }
            gj_grow(o);
            o->key[o->n] = k->s ? k->s : gm_dup("");
            k->s = NULL; gj_free(k);
            o->it[o->n] = v;
            o->n++;
            gjp_ws(p);
            if (p->i < p->n && p->s[p->i] == ',') { p->i++; continue; }
            if (p->i < p->n && p->s[p->i] == '}') { p->i++; break; }
            p->bad = 1; break;
        }
        return o;
    }
    if (c == '[') {
        p->i++;
        GJ *a = gj_arr();
        gjp_ws(p);
        if (p->i < p->n && p->s[p->i] == ']') { p->i++; return a; }
        for (;;) {
            GJ *v = gjp_value(p);
            if (p->bad) { gj_free(v); break; }
            gj_push(a, v);
            gjp_ws(p);
            if (p->i < p->n && p->s[p->i] == ',') { p->i++; continue; }
            if (p->i < p->n && p->s[p->i] == ']') { p->i++; break; }
            p->bad = 1; break;
        }
        return a;
    }
    if (c == '"') return gjp_string(p);
    if (p->n - p->i >= 4 && strncmp(p->s + p->i, "true", 4) == 0) { p->i += 4; return gj_bool(1); }
    if (p->n - p->i >= 5 && strncmp(p->s + p->i, "false", 5) == 0) { p->i += 5; return gj_bool(0); }
    if (p->n - p->i >= 4 && strncmp(p->s + p->i, "null", 4) == 0) { p->i += 4; return gj_null(); }
    if (c == '-' || c == '+' || isdigit((unsigned char)c)) return gjp_number(p);
    p->bad = 1;
    return gj_null();
}
static GJ *gj_parse(const char *text) {
    if (!text) return NULL;
    GJP p; memset(&p, 0, sizeof p);
    p.s = text; p.n = strlen(text);
    GJ *v = gjp_value(&p);
    if (p.bad) { gj_free(v); return NULL; }
    return v;
}

/* ---------------------------------------------------------------- ストア */
typedef struct { char *dir; } GMStore;

static int gm_mkdir_p(const char *path);      /* 下で定義（UTF-8 道筋対応） */

static int gm_store_open(GMStore *st, const char *dir, char *err, size_t errlen) {
    gm_zero(err, errlen);
    st->dir = gm_dup(dir && *dir ? dir : "data");
    gm_mkdir_p(st->dir);          /* 親も作る。UTF-8 の道筋でも通る */
    return 1;
}
static void gm_store_close(GMStore *st) { free(st->dir); st->dir = NULL; }

static char *gm_store_path(GMStore *st, const char *name) {
    GX g; gx_init(&g);
    gx_puts(&g, st->dir);
    gx_putc(&g, '/');
    gx_puts(&g, name);
    gx_puts(&g, ".json");
    return gx_take(&g);
}
/* ------------------------------------------------------------ UTF-8 経路の手当て
 *
 * Windows の C ランタイム（ANSI 版 fopen）は UTF-8 の道筋を受け取れない。
 * この言語のファイル名・フォルダ名は漢字と平仮名なので、必ず
 * 「UTF-8 → ワイド文字」に直してから開く。これで 页面/… も 数据/… も開ける。
 */
#ifdef _WIN32
#ifndef GM_USE_WFOPEN
#define GM_USE_WFOPEN 1
#endif
static wchar_t *gm_wpath(const char *utf8) {
    if (!utf8) return NULL;
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    if (n <= 0) return NULL;
    wchar_t *w = (wchar_t *)malloc(sizeof(wchar_t) * (size_t)n);
    if (!w) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w, n);
    return w;
}
static FILE *gm_fopen_utf8(const char *path, const char *mode) {
    wchar_t *wp = gm_wpath(path);
    if (!wp) return NULL;
    wchar_t wm[8];
    int i = 0;
    for (; mode[i] && i < 7; i++) wm[i] = (wchar_t)(unsigned char)mode[i];
    wm[i] = 0;
    FILE *f = _wfopen(wp, wm);
    free(wp);
    return f;
}
static int gm_remove_utf8(const char *path) {
    wchar_t *wp = gm_wpath(path);
    if (!wp) return -1;
    int r = _wremove(wp);
    free(wp);
    return r;
}
static int gm_rename_utf8(const char *from, const char *to) {
    wchar_t *a = gm_wpath(from), *b = gm_wpath(to);
    if (!a || !b) { free(a); free(b); return -1; }
    int r = _wrename(a, b);
    free(a); free(b);
    return r;
}
static int gm_mkdir_utf8(const char *path) {
#ifdef _WIN32
    wchar_t *wp = gm_wpath(path);
    if (!wp) return -1;
    int r = CreateDirectoryW(wp, NULL) ? 0 : -1;
    free(wp);
    return r;
#else
    return mkdir(path, 0777);
#endif
}
static int gm_isdir_utf8(const char *path) {
    wchar_t *wp = gm_wpath(path);
    if (!wp) return 0;
    DWORD a = GetFileAttributesW(wp);
    free(wp);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
static int gm_file_exists_utf8(const char *path) {
    wchar_t *wp = gm_wpath(path);
    if (!wp) return 0;
    DWORD a = GetFileAttributesW(wp);
    free(wp);
    return a != INVALID_FILE_ATTRIBUTES;
}
#else
static FILE *gm_fopen_utf8(const char *path, const char *mode) { return fopen(path, mode); }
static int gm_remove_utf8(const char *path) { return remove(path); }
static int gm_rename_utf8(const char *from, const char *to) { return rename(from, to); }
static int gm_mkdir_utf8(const char *path) { return mkdir(path, 0777); }
static int gm_isdir_utf8(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return (st.st_mode & S_IFMT) == S_IFDIR;
}
static int gm_file_exists_utf8(const char *path) { return access(path, 0) == 0; }
#endif

static char *gm_read_file(const char *path, size_t *outlen) {
    FILE *f = gm_fopen_utf8(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz < 0) sz = 0;
    fseek(f, 0, SEEK_SET);
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    buf[got] = 0;
    fclose(f);
    if (outlen) *outlen = got;
    return buf;
}
static int gm_write_file(const char *path, const char *data, size_t len) {
    char tmp[1200];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = gm_fopen_utf8(tmp, "wb");
    if (!f) return 0;
    size_t wrote = fwrite(data, 1, len, f);
    int ok = (wrote == len);
    if (fclose(f) != 0) ok = 0;
    if (!ok) return 0;
    gm_remove_utf8(path);
    return gm_rename_utf8(tmp, path) == 0;
}
static GJ *gm_store_load_all(GMStore *st, const char *name, char *err, size_t errlen) {
    gm_zero(err, errlen);
    char *path = gm_store_path(st, name);
    size_t len = 0;
    char *text = gm_read_file(path, &len);
    free(path);
    if (!text) return gj_arr();
    GJ *v = gj_parse(text);
    free(text);
    if (!v) { gm_err(err, errlen, "store: %s の JSON が壊れています", name); return gj_arr(); }
    if (v->k != GJ_ARR) { gj_free(v); return gj_arr(); }
    return v;
}
static int gm_store_save_all(GMStore *st, const char *name, const GJ *arr, char *err, size_t errlen) {
    gm_zero(err, errlen);
    char *path = gm_store_path(st, name);
    GX g; gx_init(&g);
    gj_dump(&g, arr);
    gx_putc(&g, '\n');
    int ok = gm_write_file(path, gx_str(&g), g.n);
    gx_free(&g);
    free(path);
    if (!ok) gm_err(err, errlen, "store: %s に書けません", name);
    return ok;
}
static double gm_store_next_id(const GJ *arr) {
    double maxid = 0;
    for (int i = 0; i < gj_len(arr); i++) {
        double id = gj_getn(gj_at(arr, i), "id", 0);
        if (id > maxid) maxid = id;
    }
    return maxid + 1;
}
static double gm_now(void) { return (double)time(NULL); }

/* ------------------------------------------------------------ UTF-8 の手当て
 *
 * コマンド行は OS の文字コード（Windows なら CP932/CP936 など）で届く。
 * そのまま保存すると data/*.json が壊れた UTF-8 になるので、
 * 「正しい UTF-8 でなければ OS の文字コードとみなして直す」関数をここに置く。
 * 言語の実装はこれを呼ぶだけでよい（各言語が個別に持つ必要はない）。
 */
static int gm_u8_valid(const char *s) {
    if (!s) return 1;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        int need;
        if (*p < 0x80) { p++; continue; }
        else if ((*p & 0xE0) == 0xC0) { need = 1; if (*p < 0xC2) return 0; }
        else if ((*p & 0xF0) == 0xE0) { need = 2; }
        else if ((*p & 0xF8) == 0xF0) { need = 3; if (*p > 0xF4) return 0; }
        else return 0;
        if (p[1] == 0) return 0;
        for (int i = 1; i <= need; i++) {
            if (!p[i]) return 0;
            if ((p[i] & 0xC0) != 0x80) return 0;
        }
        p += need + 1;
    }
    return 1;
}

static char *gm_u8_repair(const char *s) {
    if (!s) return gm_dup("");
    if (gm_u8_valid(s)) return gm_dup(s);
#ifdef _WIN32
    {
        int wn = MultiByteToWideChar(CP_ACP, 0, s, -1, NULL, 0);
        if (wn > 0) {
            wchar_t *w = (wchar_t *)calloc((size_t)wn + 1, sizeof(wchar_t));
            if (!w) exit(9);
            if (MultiByteToWideChar(CP_ACP, 0, s, -1, w, wn) > 0) {
                int un = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
                if (un > 0) {
                    char *r = (char *)calloc((size_t)un + 1, 1);
                    if (!r) exit(9);
                    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, r, un, NULL, NULL) > 0) {
                        free(w);
                        if (gm_u8_valid(r)) return r;
                        free(r);
                    } else {
                        free(r);
                    }
                }
            }
            free(w);
        }
    }
#endif
    /* 直せなかったバイトは U+FFFD に落として、少なくとも壊れた UTF-8 を残さない */
    {
        GX g; gx_init(&g);
        const unsigned char *p = (const unsigned char *)s;
        while (*p) {
            if (*p < 0x80) { gx_putc(&g, (char)*p); p++; continue; }
            int need = 0;
            if ((*p & 0xE0) == 0xC0) need = 1;
            else if ((*p & 0xF0) == 0xE0) need = 2;
            else if ((*p & 0xF8) == 0xF0) need = 3;
            int ok = need > 0;
            for (int i = 1; ok && i <= need; i++) if (!p[i] || (p[i] & 0xC0) != 0x80) ok = 0;
            if (ok) { gx_putn(&g, (const char *)p, (size_t)need + 1); p += need + 1; }
            else { gx_puts(&g, "\xEF\xBF\xBD"); p++; }
        }
        return gx_take(&g);
    }
}

/* ルート（programs/ と data/ の親）。ホストが起動時に設定する。
 * 言語の組込（保存・読込など）はこれ経由で保存先を開く。
 *
 * 保存先の名前は**アプリ側が決める**。言語は既定値しか持たない:
 *   環境変数 ENISHI_DATA_DIR があればそれ、無ければ "data"。
 * 言語が特定アプリのディレクトリ名を焼き込むことはしない。 */
static char *gm_host_root = NULL;
static char *gm_host_datadir(void) {
    const char *root = gm_host_root ? gm_host_root : ".";
    const char *sub = getenv("ENISHI_DATA_DIR");
    if (!sub || !*sub) sub = "data";
    GX g; gx_init(&g);
    gx_puts(&g, root);
    gx_puts(&g, "/");
    gx_puts(&g, sub);
    return gx_take(&g);
}

/* ---------------------------------------------------------------- 実装フック */
typedef struct EvProg EvProg;

const char *gm_meta(void);               /* JSON 文字列 */
GJ *gm_tokens(void);                     /* 所有権は呼び手 */
GJ *gm_builtins(void);                   /* 所有権は呼び手 */
GJ *gm_programs(void);                   /* [{route,file}] 所有権は呼び手 */
int gm_selftest(GX *out);                /* 0 = ok */

EvProg *ev_load(const char *path, char *err, size_t errlen);
void ev_release(EvProg *p);
GJ *ev_invoke(EvProg *p, const char *fn, const GJ *req, char *err, size_t errlen);
GJ *ev_eval(const char *source, const char *fn, const GJ *req, char *err, size_t errlen);
GJ *ev_ast(const char *source, char *err, size_t errlen);

/* ---- 対話（REPL）：行をまたいで環境（変数・手続き）が残る評価器 ----
 *   ev_repl_new()      対話セッションを作る
 *   ev_repl_eval()     一行（または溜めた複数行）を評価。out は不透明ポインタ
 *   ev_repl_incomplete()  塊が閉じていない＝継続行が要る
 *   ev_show()          値を人が読める一行にする（呼び手が free）
 *   ev_node_release()  評価結果を捨てる
 *   ev_repl_free()     片付ける（溜めた手続きの殻もここで解放）
 */
typedef struct EvRepl EvRepl;
void *ev_repl_new(void);
void ev_repl_free(void *r);
int ev_repl_eval(void *r, const char *src, void **out, char *err, size_t errlen);
int ev_repl_incomplete(const char *src);
char *ev_show(const void *node);
void ev_node_release(void *node);


/* ============ 三〜五、言語本体（旧 engine.c） ============ */
/* =====================================================================
 *  縁 ENISHI（えにし） — 言語実装
 *
 *  理念: プログラムとは 人と人との縁。文は日本語の語順（SOV）で動詞が文末。
 *  値は「縁ノード」＝ 値＋関係ラベル。数は十進固定小数点（内部 100 万倍）。
 *  添字は 1 起算。エラーは「縁切れ E-縁NN」。
 *
 *  ここだけが言語の中身。JSON・保存・CLI・描画は第二部にある。
 * ===================================================================== */

#define EN_S 1000000LL        /* 固定小数点の位取り（6 桁） */
#define EN_MAXIT 1000000      /* 繰り返しの上限 */
#define EN_MAXDEPTH 400       /* 呼び出しの深さ上限 */
#define EN_MAXARGS 16

/* =============================== 値モデル「縁ノード」 =============================== */

typedef struct EnAst EnAst;
typedef struct EnFn EnFn;
typedef struct EnEnv EnEnv;
typedef struct EnNode EnNode;
typedef struct EnCtx EnCtx;

typedef enum { EK_NIL = 0, EK_NUM, EK_STR, EK_BOOL, EK_ARR, EK_MAP, EK_FN } EKKind;

struct EnFn {
    char **params;
    int nparams;
    EnAst *body;      /* A_BLOCK */
    EnEnv *env;       /* 定義時の環境（大域） */
    char *name;
};

struct EnNode {
    EKKind k;
    long long fx;     /* 数（100 万倍） */
    int b;            /* 真偽 */
    char *s;          /* 文字 */
    char *label;      /* 縁（関係ラベル）。NULL は 無縁 */
    EnNode **it;
    char **key;       /* 連想の鍵 */
    int n, cap;
    EnFn *fn;
};

static void en_release(EnNode *v);

static EnNode *en_new(EKKind k) {
    EnNode *v = (EnNode *)calloc(1, sizeof(EnNode));
    if (!v) exit(9);
    v->k = k;
    return v;
}
static EnNode *en_nil(void) { return en_new(EK_NIL); }
static EnNode *en_num(long long fx) { EnNode *v = en_new(EK_NUM); v->fx = fx; return v; }
static EnNode *en_int(long long i) { return en_num(i * EN_S); }
static EnNode *en_bool(int b) { EnNode *v = en_new(EK_BOOL); v->b = b ? 1 : 0; return v; }
static EnNode *en_arr(void) { return en_new(EK_ARR); }
static EnNode *en_map(void) { return en_new(EK_MAP); }
static EnNode *en_str(const char *s) {
    EnNode *v = en_new(EK_STR);
    v->s = gm_dup(s ? s : "");
    return v;
}

static void en_grow(EnNode *a) {
    if (a->n < a->cap) return;
    int cap = a->cap ? a->cap * 2 : 4;
    a->it = (EnNode **)realloc(a->it, sizeof(EnNode *) * (size_t)cap);
    if (a->k == EK_MAP) a->key = (char **)realloc(a->key, sizeof(char *) * (size_t)cap);
    if (!a->it || (a->k == EK_MAP && !a->key)) exit(9);
    if (a->k == EK_MAP) for (int i = a->cap; i < cap; i++) a->key[i] = NULL;
    a->cap = cap;
}

/* 所有権を受け取って並びに積む */
static void en_push(EnNode *a, EnNode *v) {
    en_grow(a);
    a->it[a->n++] = v;
}

static EnNode *en_find(const EnNode *m, const char *k) {
    if (!m || m->k != EK_MAP) return NULL;
    for (int i = 0; i < m->n; i++)
        if (m->key[i] && strcmp(m->key[i], k) == 0) return m->it[i];
    return NULL;
}

/* 所有権を受け取って連想に入れる（既にあれば差し替え） */
static void en_setkey(EnNode *m, const char *k, EnNode *v) {
    if (m->k != EK_MAP) { en_release(v); return; }
    for (int i = 0; i < m->n; i++) {
        if (m->key[i] && strcmp(m->key[i], k) == 0) {
            en_release(m->it[i]);
            m->it[i] = v;
            return;
        }
    }
    en_grow(m);
    m->key[m->n] = gm_dup(k);
    m->it[m->n++] = v;
}

static EnNode *en_clone(const EnNode *v) {
    if (!v) return en_nil();
    EnNode *r = en_new(v->k);
    r->fx = v->fx;
    r->b = v->b;
    r->fn = v->fn;                        /* 手続きは共有（本体はプログラム所有） */
    if (v->s) r->s = gm_dup(v->s);
    if (v->label) r->label = gm_dup(v->label);
    if (v->k == EK_ARR) {
        for (int i = 0; i < v->n; i++) en_push(r, en_clone(v->it[i]));
    } else if (v->k == EK_MAP) {
        for (int i = 0; i < v->n; i++) en_setkey(r, v->key[i] ? v->key[i] : "", en_clone(v->it[i]));
    }
    return r;
}

static void en_release(EnNode *v) {
    if (!v) return;
    free(v->s);
    free(v->label);
    for (int i = 0; i < v->n; i++) en_release(v->it[i]);
    if (v->key) { for (int i = 0; i < v->n; i++) free(v->key[i]); free(v->key); }
    free(v->it);
    free(v);
}

static int en_truthy(const EnNode *v) {
    if (!v) return 0;
    switch (v->k) {
        case EK_NIL: return 0;
        case EK_BOOL: return v->b != 0;
        case EK_NUM: return v->fx != 0;
        case EK_STR: return v->s && v->s[0];
        case EK_ARR: case EK_MAP: return v->n > 0;
        default: return 1;
    }
}

static int en_equal(const EnNode *a, const EnNode *b) {
    if (!a || !b) return a == b;
    if (a->k != b->k) return 0;
    switch (a->k) {
        case EK_NIL: return 1;
        case EK_BOOL: return a->b == b->b;
        case EK_NUM: return a->fx == b->fx;
        case EK_STR: return strcmp(a->s ? a->s : "", b->s ? b->s : "") == 0;
        case EK_ARR:
            if (a->n != b->n) return 0;
            for (int i = 0; i < a->n; i++) if (!en_equal(a->it[i], b->it[i])) return 0;
            return 1;
        case EK_MAP:
            if (a->n != b->n) return 0;
            for (int i = 0; i < a->n; i++) {
                EnNode *o = en_find(b, a->key[i] ? a->key[i] : "");
                if (!o || !en_equal(a->it[i], o)) return 0;
            }
            return 1;
        default: return a->fn == b->fn;
    }
}

/* 数を「1.5」「42」のように書き出す */
static void en_fx_text(long long fx, char *buf, size_t buflen) {
    int neg = fx < 0;
    unsigned long long a = (unsigned long long)(neg ? -(unsigned long long)fx : (unsigned long long)fx);
    unsigned long long ip = a / (unsigned long long)EN_S;
    unsigned long long fp = a % (unsigned long long)EN_S;
    if (fp == 0) {
        snprintf(buf, buflen, "%s%llu", neg ? "-" : "", ip);
        return;
    }
    char frac[8];
    snprintf(frac, sizeof frac, "%06llu", fp);
    int len = 6;
    while (len > 0 && frac[len - 1] == '0') len--;
    frac[len] = 0;
    snprintf(buf, buflen, "%s%llu.%s", neg ? "-" : "", ip, frac);
}

/* =============================== UTF-8 小物 =============================== */

static int en_u8dec(const char *s, unsigned *cp, int *len) {
    const unsigned char *p = (const unsigned char *)s;
    if (p[0] < 0x80) { *cp = p[0]; *len = 1; return 1; }
    int n = 0;
    unsigned v = 0;
    if ((p[0] & 0xE0) == 0xC0) { n = 2; v = p[0] & 0x1F; }
    else if ((p[0] & 0xF0) == 0xE0) { n = 3; v = p[0] & 0x0F; }
    else if ((p[0] & 0xF8) == 0xF0) { n = 4; v = p[0] & 0x07; }
    else { *cp = p[0]; *len = 1; return 1; }
    for (int k = 1; k < n; k++) {
        if (p[k] == 0) { *cp = p[0]; *len = 1; return 1; }
        if ((p[k] & 0xC0) != 0x80) { *cp = p[0]; *len = 1; return 1; }
        v = (v << 6) | (unsigned)(p[k] & 0x3F);
    }
    *cp = v;
    *len = n;
    return 1;
}

static void en_u8enc(GX *g, unsigned cp) {
    if (cp < 0x80) { gx_putc(g, (char)cp); return; }
    if (cp < 0x800) {
        gx_putc(g, (char)(0xC0 | (cp >> 6)));
        gx_putc(g, (char)(0x80 | (cp & 0x3F)));
        return;
    }
    if (cp < 0x10000) {
        gx_putc(g, (char)(0xE0 | (cp >> 12)));
        gx_putc(g, (char)(0x80 | ((cp >> 6) & 0x3F)));
        gx_putc(g, (char)(0x80 | (cp & 0x3F)));
        return;
    }
    gx_putc(g, (char)(0xF0 | (cp >> 18)));
    gx_putc(g, (char)(0x80 | ((cp >> 12) & 0x3F)));
    gx_putc(g, (char)(0x80 | ((cp >> 6) & 0x3F)));
    gx_putc(g, (char)(0x80 | (cp & 0x3F)));
}

static int en_utf8_count(const char *s) {
    int n = 0;
    const unsigned char *p = (const unsigned char *)(s ? s : "");
    while (*p) {
        if ((*p & 0xC0) != 0x80) n++;
        p++;
    }
    return n;
}

/* 文字列の i 文字目（1 起算）を取り出す。無ければ空文字 */
static char *en_utf8_at(const char *s, int idx) {
    const unsigned char *p = (const unsigned char *)(s ? s : "");
    int n = 0;
    while (*p) {
        /* 先に次の文字の先頭（継続バイトでない所）まで進める */
        while ((*p & 0xC0) == 0x80) p++;
        if (!*p) break;
        const unsigned char *q = p;
        p++;
        while ((*p & 0xC0) == 0x80) p++;
        n++;
        if (n == idx) {
            size_t len = (size_t)(p - q);
            return gm_dupn((const char *)q, len);
        }
    }
    return gm_dup("");
}

/* 値の表示（縁ラベルは出さない） */
static void en_write(GX *g, const EnNode *v) {
    if (!v) { gx_puts(g, "無縁"); return; }
    char buf[64];
    switch (v->k) {
        case EK_NIL: gx_puts(g, "無縁"); break;
        case EK_BOOL: gx_puts(g, v->b ? "まこと" : "いつわり"); break;
        case EK_NUM: en_fx_text(v->fx, buf, sizeof buf); gx_puts(g, buf); break;
        case EK_STR: gx_puts(g, v->s ? v->s : ""); break;
        case EK_ARR:
            gx_puts(g, "［");
            for (int i = 0; i < v->n; i++) { if (i) gx_puts(g, "，"); en_write(g, v->it[i]); }
            gx_puts(g, "］");
            break;
        case EK_MAP:
            gx_puts(g, "｛");
            for (int i = 0; i < v->n; i++) {
                if (i) gx_puts(g, "，");
                gx_puts(g, "「");
                gx_puts(g, v->key[i] ? v->key[i] : "");
                gx_puts(g, "」：");
                en_write(g, v->it[i]);
            }
            gx_puts(g, "｝");
            break;
        case EK_FN: gx_puts(g, "手続き"); break;
    }
}

static char *en_text(const EnNode *v) {
    GX g;
    gx_init(&g);
    en_write(&g, v);
    return gx_take(&g);
}

/* =============================== 環境 =============================== */

struct EnEnv {
    char **name;
    EnNode **val;
    int n, cap;
    EnEnv *up;
};

static EnEnv *en_env_new(EnEnv *up) {
    EnEnv *e = (EnEnv *)calloc(1, sizeof(EnEnv));
    if (!e) exit(9);
    e->up = up;
    return e;
}

static void en_env_free(EnEnv *e) {
    if (!e) return;
    for (int i = 0; i < e->n; i++) { free(e->name[i]); en_release(e->val[i]); }
    free(e->name);
    free(e->val);
    free(e);
}

static void en_env_bind_own(EnEnv *e, const char *name, EnNode *v) {
    for (int i = 0; i < e->n; i++) {
        if (strcmp(e->name[i], name) == 0) {
            en_release(e->val[i]);
            e->val[i] = v;
            return;
        }
    }
    if (e->n >= e->cap) {
        int cap = e->cap ? e->cap * 2 : 8;
        e->name = (char **)realloc(e->name, sizeof(char *) * (size_t)cap);
        e->val = (EnNode **)realloc(e->val, sizeof(EnNode *) * (size_t)cap);
        if (!e->name || !e->val) exit(9);
        e->cap = cap;
    }
    e->name[e->n] = gm_dup(name);
    e->val[e->n++] = v;
}

static void en_env_bind(EnEnv *e, const char *name, const EnNode *v) {
    en_env_bind_own(e, name, en_clone(v));
}

static EnNode *en_env_get(EnEnv *e, const char *name) {
    for (EnEnv *p = e; p; p = p->up)
        for (int i = 0; i < p->n; i++)
            if (strcmp(p->name[i], name) == 0) return p->val[i];
    return NULL;
}

/* =============================== 手続きの置き場 =============================== */

typedef struct { EnFn **it; int n, cap; } EnPool;

static void en_pool_add(EnPool *p, EnFn *f) {
    if (p->n >= p->cap) {
        int cap = p->cap ? p->cap * 2 : 16;
        p->it = (EnFn **)realloc(p->it, sizeof(EnFn *) * (size_t)cap);
        if (!p->it) exit(9);
        p->cap = cap;
    }
    p->it[p->n++] = f;
}

/* 手続きの殻だけを捨てる（本体の構文木は AST 側が持っている） */
static void en_pool_free(EnPool *p) {
    for (int i = 0; i < p->n; i++) {
        EnFn *f = p->it[i];
        if (!f) continue;
        for (int k = 0; k < f->nparams; k++) free(f->params[k]);
        free(f->params);
        free(f->name);
        free(f);
    }
    free(p->it);
    p->it = NULL;
    p->n = p->cap = 0;
}

/* =============================== 実行の文脈 =============================== */

struct EnCtx {
    char err[700];
    EnPool pool;
    GMStore store;
    int store_open;
    EnEnv *global;
    int depth;
    int returning;
    int line;
};

static void en_fail(EnCtx *c, int code, int line, const char *fmt, ...) {
    char msg[420];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    snprintf(c->err, sizeof c->err, "縁切れ E-縁%02d: %d 行目: %s", code, line, msg);
}

static int en_call_fn(EnCtx *c, EnNode *fv, EnNode **args, int nargs, int line, EnNode **out);

/* =============================== GJ との交換 =============================== */

static EnNode *en_from_gj(const GJ *j) {
    if (!j) return en_nil();
    switch (j->k) {
        case GJ_NULL: return en_nil();
        case GJ_BOOL: return en_bool(j->b);
        case GJ_NUM: {
            double d = j->num;
            if (d != d) return en_nil();
            if (d > 9.0e12) d = 9.0e12;
            if (d < -9.0e12) d = -9.0e12;
            return en_num((long long)llround(d * (double)EN_S));
        }
        case GJ_STR: return en_str(j->s ? j->s : "");
        case GJ_ARR: {
            EnNode *a = en_arr();
            for (int i = 0; i < j->n; i++) en_push(a, en_from_gj(j->it[i]));
            return a;
        }
        case GJ_OBJ: {
            EnNode *m = en_map();
            for (int i = 0; i < j->n; i++) en_setkey(m, j->key[i] ? j->key[i] : "", en_from_gj(j->it[i]));
            return m;
        }
    }
    return en_nil();
}

static GJ *en_to_gj(const EnNode *v) {
    if (!v) return gj_null();
    switch (v->k) {
        case EK_NIL: return gj_null();
        case EK_BOOL: return gj_bool(v->b);
        case EK_NUM: return gj_num((double)v->fx / (double)EN_S);
        case EK_STR: return gj_str(v->s ? v->s : "");
        case EK_ARR: {
            GJ *a = gj_arr();
            for (int i = 0; i < v->n; i++) gj_push(a, en_to_gj(v->it[i]));
            return a;
        }
        case EK_MAP: {
            GJ *o = gj_obj();
            for (int i = 0; i < v->n; i++) gj_set(o, v->key[i] ? v->key[i] : "", en_to_gj(v->it[i]));
            return o;
        }
        default: return gj_str("手続き");
    }
}

/* 対話用の表示：値を「人が読める形」で書き出す。
 *   ［1，2，3］      → [1, 2, 3]
 *   ｛「a」：1｝      → {a: 1}
 *   無縁            → （無縁）
 *   手続き           → <手続き> */
static void en_show_node(GX *g, const EnNode *v, int depth) {
    if (!v) { gx_puts(g, "（無縁）"); return; }
    if (depth > 8) { gx_puts(g, "…"); return; }
    switch (v->k) {
        case EK_NIL: gx_puts(g, "（無縁）"); break;
        case EK_BOOL: gx_puts(g, v->b ? "まこと" : "いつわり"); break;
        case EK_NUM: {
            /* 整数なら小数点を出さない（対話で 3.000000 は読みにくい） */
            long long ip = v->fx / EN_S, frac = v->fx % EN_S;
            if (frac < 0) frac = -frac;
            if (frac == 0) gx_printf(g, "%lld", ip);
            else {
                char buf[64]; snprintf(buf, sizeof buf, "%lld.%06lld", ip, frac);
                size_t n = strlen(buf);
                while (n > 0 && buf[n - 1] == '0') buf[--n] = 0;
                gx_puts(g, buf);
            }
            break;
        }
        case EK_STR: gx_puts(g, v->s ? v->s : ""); break;
        case EK_ARR:
            gx_puts(g, "[");
            for (int i = 0; i < v->n; i++) {
                if (i) gx_puts(g, ", ");
                if (i >= 8) { gx_printf(g, "…（还有 %d 项）", v->n - i); break; }
                en_show_node(g, v->it[i], depth + 1);
            }
            gx_puts(g, "]");
            break;
        case EK_MAP:
            gx_puts(g, "{");
            for (int i = 0; i < v->n; i++) {
                if (i) gx_puts(g, ", ");
                if (i >= 12) { gx_printf(g, "…（还有 %d 个键）", v->n - i); break; }
                gx_puts(g, v->key[i] ? v->key[i] : "");
                gx_puts(g, ": ");
                if (depth >= 2) gx_puts(g, "…");
                else en_show_node(g, v->it[i], depth + 1);
            }
            gx_puts(g, "}");
            break;
        default: gx_puts(g, "<手続き>"); break;
    }
}

/* =============================== 字句 =============================== */

typedef enum {
    TK_WORD = 0, TK_STR, TK_NUM, TK_LP, TK_RP, TK_LB, TK_RB, TK_LC, TK_RC,
    TK_COMMA, TK_COLON, TK_EOL, TK_EOF
} TK;

typedef struct { TK k; char *s; long long fx; int line; } EnTok;
typedef struct { EnTok *t; int n, cap; } EnToks;

static void en_tok_push(EnToks *a, TK k, const char *s, long long fx, int line) {
    if (a->n >= a->cap) {
        int cap = a->cap ? a->cap * 2 : 64;
        a->t = (EnTok *)realloc(a->t, sizeof(EnTok) * (size_t)cap);
        if (!a->t) exit(9);
        a->cap = cap;
    }
    a->t[a->n].k = k;
    a->t[a->n].s = s ? gm_dup(s) : NULL;
    a->t[a->n].fx = fx;
    a->t[a->n].line = line;
    a->n++;
}

static void en_toks_free(EnToks *a) {
    for (int i = 0; i < a->n; i++) free(a->t[i].s);
    free(a->t);
    a->t = NULL;
    a->n = a->cap = 0;
}

static int en_struct_cp(unsigned cp) {
    switch (cp) {
        case 0x300C: case 0x300D: case 0x300E: case 0x300F:  /* 「」『』 */
        case 0xFF08: case 0xFF09: case '(': case ')':
        case 0xFF3B: case 0xFF3D: case '[': case ']':
        case 0xFF5B: case 0xFF5D: case '{': case '}':
        case 0xFF0C: case ',': case 0xFF1A: case ':':
        case 0xFF03: case '#':
        case 0x3001: case 0x3002:                            /* 、。 */
            return 1;
        default:
            return 0;
    }
}

/* 語を数として読む（全角数字・_ も受ける）。読めなければ 0 */
static int en_word_number(const char *w, long long *out) {
    if (!w || !*w) return 0;
    char b[160];
    size_t m = 0;
    const char *p = w;
    while (*p) {
        unsigned cp;
        int len;
        en_u8dec(p, &cp, &len);
        p += len;
        if (cp == '_') continue;
        if (m + 2 >= sizeof b) return 0;
        if (cp == 0xFF0D || cp == 0x2212 || cp == '-') { if (m) return 0; b[m++] = '-'; continue; }
        if (cp == 0xFF0B || cp == '+') { if (m) return 0; b[m++] = '+'; continue; }
        if (cp >= 0xFF10 && cp <= 0xFF19) { b[m++] = (char)('0' + (cp - 0xFF10)); continue; }
        if (cp == 0xFF0E) { b[m++] = '.'; continue; }
        if (cp < 0x80) { b[m++] = (char)cp; continue; }
        return 0;
    }
    b[m] = 0;
    size_t i = 0;
    int neg = 0;
    if (b[0] == '+' || b[0] == '-') { neg = (b[0] == '-'); i = 1; }
    if (!isdigit((unsigned char)b[i])) return 0;
    unsigned long long ip = 0;
    int nd = 0;
    for (; isdigit((unsigned char)b[i]); i++) {
        if (nd < 15) ip = ip * 10 + (unsigned long long)(b[i] - '0');
        nd++;
    }
    if (nd > 12) return 0;
    char frac[6] = { '0', '0', '0', '0', '0', '0' };
    if (b[i] == '.') {
        i++;
        int fd = 0;
        while (isdigit((unsigned char)b[i])) {
            if (fd < 6) frac[fd++] = b[i];
            i++;
        }
    }
    if (b[i] != 0) return 0;
    long long f = 0;
    for (int k = 0; k < 6; k++) f = f * 10 + (frac[k] - '0');
    long long v = (long long)ip * EN_S + f;
    *out = neg ? -v : v;
    return 1;
}

static int en_scan(const char *src, EnToks *out, char *err, size_t errlen) {
    size_t i = 0, n = strlen(src);
    int line = 1, depth = 0;
    GX w;
    gx_init(&w);
    if (n >= 3 && (unsigned char)src[0] == 0xEF && (unsigned char)src[1] == 0xBB && (unsigned char)src[2] == 0xBF) i = 3;
    while (i < n) {
        unsigned cp;
        int len;
        en_u8dec(src + i, &cp, &len);
        if (cp == ' ' || cp == '\t' || cp == '\r' || cp == 0x3000) { i += (size_t)len; continue; }
        if (cp == '\n') {
            i += (size_t)len;
            if (depth == 0) en_tok_push(out, TK_EOL, NULL, 0, line);
            line++;
            continue;
        }
        if (cp == 0xFF03 || cp == '#') {
            while (i < n && src[i] != '\n') i++;
            continue;
        }
        if (cp == 0x3001 || cp == 0x3002) {   /* 、。も文の区切り */
            i += (size_t)len;
            if (depth == 0) en_tok_push(out, TK_EOL, NULL, 0, line);
            continue;
        }
        if (cp == 0x300C || cp == 0x300E) {   /* 文字列 「…」『…』 */
            unsigned close = (cp == 0x300C) ? 0x300D : 0x300F;
            i += (size_t)len;
            GX s;
            gx_init(&s);
            int closed = 0;
            while (i < n) {
                unsigned c2;
                int l2;
                en_u8dec(src + i, &c2, &l2);
                if (c2 == close) { i += (size_t)l2; closed = 1; break; }
                if (c2 == 0xFF3C || c2 == '\\') {
                    i += (size_t)l2;
                    if (i >= n) break;
                    unsigned c3;
                    int l3;
                    en_u8dec(src + i, &c3, &l3);
                    i += (size_t)l3;
                    if (c3 == 0xFF3C || c3 == '\\') gx_putc(&s, '\\');
                    else if (c3 == 'n') gx_putc(&s, '\n');
                    else if (c3 == 't') gx_putc(&s, '\t');
                    else en_u8enc(&s, c3);
                    continue;
                }
                if (c2 == '\n') line++;
                en_u8enc(&s, c2);
                i += (size_t)l2;
            }
            if (!closed) {
                gm_err(err, errlen, "縁切れ E-縁20: %d 行目: 文字列 「…」 が閉じていません", line);
                gx_free(&s);
                gx_free(&w);
                return 0;
            }
            en_tok_push(out, TK_STR, gx_str(&s), 0, line);
            gx_free(&s);
            continue;
        }
        if (cp == 0xFF08 || cp == '(') { i += (size_t)len; en_tok_push(out, TK_LP, NULL, 0, line); depth++; continue; }
        if (cp == 0xFF09 || cp == ')') { i += (size_t)len; if (depth > 0) depth--; en_tok_push(out, TK_RP, NULL, 0, line); continue; }
        if (cp == 0xFF3B || cp == '[') {
            size_t j = i + (size_t)len;
            if (j < n) {
                unsigned c2;
                int l2;
                en_u8dec(src + j, &c2, &l2);
                if (c2 == 0xFF3D || c2 == ']') {
                    en_tok_push(out, TK_WORD, "［］", 0, line);
                    i = j + (size_t)l2;
                    continue;
                }
            }
            i += (size_t)len;
            en_tok_push(out, TK_LB, NULL, 0, line);
            depth++;
            continue;
        }
        if (cp == 0xFF3D || cp == ']') { i += (size_t)len; if (depth > 0) depth--; en_tok_push(out, TK_RB, NULL, 0, line); continue; }
        if (cp == 0xFF5B || cp == '{') {
            size_t j = i + (size_t)len;
            if (j < n) {
                unsigned c2;
                int l2;
                en_u8dec(src + j, &c2, &l2);
                if (c2 == 0xFF5D || c2 == '}') {
                    en_tok_push(out, TK_WORD, "｛｝", 0, line);
                    i = j + (size_t)l2;
                    continue;
                }
            }
            i += (size_t)len;
            en_tok_push(out, TK_LC, NULL, 0, line);
            depth++;
            continue;
        }
        if (cp == 0xFF5D || cp == '}') { i += (size_t)len; if (depth > 0) depth--; en_tok_push(out, TK_RC, NULL, 0, line); continue; }
        if (cp == 0xFF0C || cp == ',') { i += (size_t)len; en_tok_push(out, TK_COMMA, NULL, 0, line); continue; }
        if (cp == 0xFF1A || cp == ':') { i += (size_t)len; en_tok_push(out, TK_COLON, NULL, 0, line); continue; }
        /* 語 */
        gx_clear(&w);
        while (i < n) {
            unsigned c2;
            int l2;
            en_u8dec(src + i, &c2, &l2);
            if (c2 == ' ' || c2 == '\t' || c2 == '\r' || c2 == '\n' || c2 == 0x3000) break;
            if (en_struct_cp(c2)) break;
            en_u8enc(&w, c2);
            i += (size_t)l2;
        }
        if (w.n == 0) { i++; continue; }
        {
            long long fx = 0;
            if (en_word_number(gx_str(&w), &fx)) en_tok_push(out, TK_NUM, gx_str(&w), fx, line);
            else en_tok_push(out, TK_WORD, gx_str(&w), 0, line);
        }
    }
    en_tok_push(out, TK_EOF, NULL, 0, line);
    gx_free(&w);
    return 1;
}

/* =============================== 組込関数 =============================== */

enum {
    BI_ADD = 1, BI_SUB, BI_MUL, BI_DIV, BI_MOD, BI_EQ, BI_LT, BI_GT,
    BI_STR, BI_NUM, BI_LEN, BI_CAT, BI_ARR, BI_MAP, BI_GET, BI_SETP,
    BI_APPEND, BI_REPLACE, BI_MERGE, BI_LOAD, BI_SAVE, BI_NOW, BI_SHOW,
    BI_RANGE, BI_FILTER, BI_MAPF, BI_SORT, BI_LABEL, BI_NOT, BI_AND, BI_OR,
    BI_FETCH, BI_BRACK,
    /* 縁を ひろげる: 別の縁文（モジュール）の手続きを まねく */
    BI_INVOKE
};

typedef struct { const char *w; int id; int amin, amax; } EnBiA;

static const EnBiA EN_BI[] = {
    { "たす", BI_ADD, 2, 2 }, { "くわえる", BI_ADD, 2, 2 }, { "＋", BI_ADD, 2, 2 }, { "+", BI_ADD, 2, 2 },
    { "ひく", BI_SUB, 2, 2 }, { "のぞく", BI_SUB, 2, 2 }, { "−", BI_SUB, 2, 2 }, { "－", BI_SUB, 2, 2 }, { "-", BI_SUB, 2, 2 },
    { "かける", BI_MUL, 2, 2 }, { "しげく", BI_MUL, 2, 2 }, { "×", BI_MUL, 2, 2 }, { "*", BI_MUL, 2, 2 },
    { "わる", BI_DIV, 2, 2 }, { "わける", BI_DIV, 2, 2 }, { "÷", BI_DIV, 2, 2 }, { "/", BI_DIV, 2, 2 },
    { "あまり", BI_MOD, 2, 2 }, { "のこり", BI_MOD, 2, 2 }, { "％", BI_MOD, 2, 2 }, { "%", BI_MOD, 2, 2 },
    { "ひとしい", BI_EQ, 2, 2 }, { "おなじ", BI_EQ, 2, 2 }, { "＝", BI_EQ, 2, 2 }, { "=", BI_EQ, 2, 2 },
    { "ちいさい", BI_LT, 2, 2 }, { "ひくい", BI_LT, 2, 2 }, { "＜", BI_LT, 2, 2 }, { "<", BI_LT, 2, 2 },
    { "おおきい", BI_GT, 2, 2 }, { "たかい", BI_GT, 2, 2 }, { "＞", BI_GT, 2, 2 }, { ">", BI_GT, 2, 2 },
    { "もじに", BI_STR, 1, 1 }, { "かきあらわす", BI_STR, 1, 1 }, { "〝", BI_STR, 1, 1 },
    { "かずに", BI_NUM, 1, 1 }, { "よみとる", BI_NUM, 1, 1 }, { "〟", BI_NUM, 1, 1 },
    { "ながさ", BI_LEN, 1, 1 }, { "かぞえ", BI_LEN, 1, 1 }, { "｜", BI_LEN, 1, 1 },
    { "かぞえる", BI_LEN, 1, 1 }, { "はかる", BI_LEN, 1, 1 }, { "かず", BI_LEN, 1, 1 },
    { "つらねる", BI_CAT, 2, -1 }, { "つなげる", BI_CAT, 2, -1 }, { "＋＋", BI_CAT, 2, -1 },
    { "ならべる", BI_ARR, 0, -1 }, { "れつ", BI_ARR, 0, -1 }, { "［］", BI_BRACK, 0, -1 },
    { "しるし", BI_MAP, 0, -1 }, { "くみ", BI_MAP, 0, -1 }, { "｛｝", BI_MAP, 0, -1 },
    { "よみだす", BI_GET, 2, 2 }, { "ひきだす", BI_GET, 2, 2 }, { "ひろう", BI_GET, 2, 2 }, { "とりだす", BI_GET, 2, 2 },
    { "いれこむ", BI_SETP, 3, 3 }, { "おきいれる", BI_SETP, 3, 3 }, { "←", BI_SETP, 3, 3 },
    { "いれる", BI_SETP, 3, 3 }, { "おく", BI_SETP, 3, 3 }, { "うめこむ", BI_SETP, 3, 3 },
    { "つけたす", BI_APPEND, 2, 2 }, { "そえる", BI_APPEND, 2, 2 }, { "≫", BI_APPEND, 2, 2 },
    { "おきかえる", BI_REPLACE, 3, 3 }, { "いれかえる", BI_REPLACE, 3, 3 }, { "⇔", BI_REPLACE, 3, 3 },
    { "あわせる", BI_MERGE, 2, 2 }, { "まとめる", BI_MERGE, 2, 2 }, { "∪", BI_MERGE, 2, 2 },
    { "ひらきだす", BI_LOAD, 1, 1 }, { "ひらきたす", BI_LOAD, 1, 1 }, { "↥", BI_LOAD, 1, 1 },
    { "あける", BI_LOAD, 1, 1 }, { "とりよせる", BI_LOAD, 1, 1 },
    { "しまいこむ", BI_SAVE, 2, 2 }, { "おさめこむ", BI_SAVE, 2, 2 }, { "↧", BI_SAVE, 2, 2 },
    { "おさめる", BI_SAVE, 2, 2 }, { "たくわえる", BI_SAVE, 2, 2 },
    { "げんざい", BI_NOW, 0, 0 }, { "とき", BI_NOW, 0, 0 }, { "⌚", BI_NOW, 0, 0 },
    { "かきだす", BI_SHOW, 1, -1 }, { "しるしだす", BI_SHOW, 1, -1 }, { "»", BI_SHOW, 1, -1 },
    { "しるす", BI_SHOW, 1, 1 }, { "のこす", BI_SHOW, 1, 1 }, { "かきとめる", BI_SHOW, 1, 1 },
    { "あいだ", BI_RANGE, 2, 2 }, { "はんい", BI_RANGE, 2, 2 }, { "…", BI_RANGE, 2, 2 },
    { "えらぶ", BI_FILTER, 2, 2 }, { "こす", BI_FILTER, 2, 2 }, { "⌕", BI_FILTER, 2, 2 },
    { "うつす", BI_MAPF, 2, 2 }, { "はねかえる", BI_MAPF, 2, 2 }, { "↦", BI_MAPF, 2, 2 },
    { "ならべかえる", BI_SORT, 1, 1 }, { "そろえる", BI_SORT, 1, 1 }, { "⇅", BI_SORT, 1, 1 },
    { "えにし", BI_LABEL, 1, 1 }, { "むすびめ", BI_LABEL, 1, 1 }, { "⋈", BI_LABEL, 1, 1 },
    { "ことならず", BI_NOT, 1, 1 }, { "にあらず", BI_NOT, 1, 1 }, { "¬", BI_NOT, 1, 1 },
    { "とともに", BI_AND, 2, 2 }, { "および", BI_AND, 2, 2 }, { "∧", BI_AND, 2, 2 },
    { "あるいは", BI_OR, 2, 2 }, { "もしくは", BI_OR, 2, 2 }, { "∨", BI_OR, 2, 2 },
    { "とりだす", BI_FETCH, 1, 2 },
    /* 縁文を ひきこむ（別の縁文の手続きを まねく）: 道筋 と 名前 と 要求 */
    { "ひきこむ", BI_INVOKE, 2, 3 }, { "まねく", BI_INVOKE, 2, 3 }, { "よびよせる", BI_INVOKE, 2, 3 },
};

static int en_bi_lookup(const char *w) {
    if (!w) return -1;
    for (size_t i = 0; i < sizeof EN_BI / sizeof EN_BI[0]; i++)
        if (strcmp(EN_BI[i].w, w) == 0) return EN_BI[i].id;
    return -1;
}

static void en_bi_arity(int id, int *amin, int *amax) {
    for (size_t i = 0; i < sizeof EN_BI / sizeof EN_BI[0]; i++) {
        if (EN_BI[i].id == id) { *amin = EN_BI[i].amin; *amax = EN_BI[i].amax; return; }
    }
    *amin = 0;
    *amax = 0;
}

/* 綴りの役割（キーワードか組込か） */
#define MK_WO 1
#define MK_TO 2
#define MK_FROM 3
#define MK_DE 4
#define MK_INFIX 5
#define MK_PREFIX 6

/* =============================== 構文木 =============================== */

typedef enum {
    A_NUM = 1, A_STR, A_BOOL, A_NIL, A_IDENT, A_ARR, A_MAP, A_BUILTIN,
    A_CALL, A_BIND, A_SAVE, A_IF, A_LOOP, A_DEF, A_RET, A_BLOCK
} AK;

struct EnAst {
    AK k;
    int line;
    int bi;
    int mark;
    int b;
    long long fx;
    char *s;
    EnAst **it;
    int n, cap;
    char **key;
    int nkey, keycap;
};

static EnAst *en_ast_new(AK k, int line) {
    EnAst *a = (EnAst *)calloc(1, sizeof(EnAst));
    if (!a) exit(9);
    a->k = k;
    a->line = line;
    return a;
}

static void en_ast_free(EnAst *a) {
    if (!a) return;
    free(a->s);
    for (int i = 0; i < a->n; i++) en_ast_free(a->it[i]);
    for (int i = 0; i < a->nkey; i++) free(a->key[i]);
    free(a->it);
    free(a->key);
    free(a);
}

static void en_ast_push(EnAst *a, EnAst *c) {
    if (a->n >= a->cap) {
        int cap = a->cap ? a->cap * 2 : 4;
        a->it = (EnAst **)realloc(a->it, sizeof(EnAst *) * (size_t)cap);
        if (!a->it) exit(9);
        a->cap = cap;
    }
    a->it[a->n++] = c;
}

static void en_ast_key(EnAst *a, const char *s) {
    if (a->nkey >= a->keycap) {
        int cap = a->keycap ? a->keycap * 2 : 4;
        a->key = (char **)realloc(a->key, sizeof(char *) * (size_t)cap);
        if (!a->key) exit(9);
        a->keycap = cap;
    }
    a->key[a->nkey++] = gm_dup(s);
}

/* =============================== 語の役割判定 =============================== */

static int en_w(const EnTok *t, const char *s) {
    return t && t->k == TK_WORD && t->s && strcmp(t->s, s) == 0;
}

static int en_in_list(const char *w, const char *const *list) {
    if (!w) return 0;
    for (int i = 0; list[i]; i++) if (strcmp(list[i], w) == 0) return 1;
    return 0;
}

static const char *const EN_BIND_VERB[] = { "たのむ", "むすぶ", "つなぐ", NULL };
static const char *const EN_CALL_VERB[] = { "よぶ", "よびだす", "こえかける", NULL };
static const char *const EN_SAVE_VERB[] = { "おさめる", "たくわえる", "しまいこむ", "おさめこむ", "↧", NULL };
static const char *const EN_RET_VERB[] = { "もどす", "わたす", "かえしあたえる", NULL };
static const char *const EN_END_VERB[] = { "おわる", "むすぶ", "しまい", "まで", NULL };
static const char *const EN_ELSE_WORD[] = { "ちがえば", "さもなくば", "なければ", NULL };
static const char *const EN_IF_WORD[] = { "かりに", "まし", "もしも", NULL };
static const char *const EN_DEF_WORD[] = { "つくる", "しつらえる", "こしらえる", NULL };
static const char *const EN_LOOP_VERB[] = { "くりかえす", "かさねる", "めぐる", NULL };
static const char *const EN_RESERVED[] = {
    "かりに", "まし", "もしも", "ちがえば", "さもなくば", "なければ",
    "おわる", "むすぶ", "しまい", "まで", "もどす", "わたす", "かえしあたえる",
    "つくる", "しつらえる", "こしらえる", "くりかえす", "かさねる", "めぐる",
    "を", "に", "が", "は", "と", "から", "で", NULL
};

static int en_is_bind_verb(const char *w) { return en_in_list(w, EN_BIND_VERB); }
static int en_is_call_verb(const char *w) { return en_in_list(w, EN_CALL_VERB); }
static int en_is_save_verb(const char *w) { return en_in_list(w, EN_SAVE_VERB); }
static int en_is_ret_verb(const char *w) { return en_in_list(w, EN_RET_VERB); }
static int en_is_end_verb(const char *w) { return en_in_list(w, EN_END_VERB); }
static int en_is_else_word(const char *w) { return en_in_list(w, EN_ELSE_WORD); }
static int en_is_if_word(const char *w) { return en_in_list(w, EN_IF_WORD); }
static int en_is_def_word(const char *w) { return en_in_list(w, EN_DEF_WORD); }
static int en_is_loop_verb(const char *w) { return en_in_list(w, EN_LOOP_VERB); }
static int en_is_reserved(const char *w) { return en_in_list(w, EN_RESERVED); }

static int en_infix_of(const char *w, int *id, int *prec) {
    if (!w) return 0;
    if (!strcmp(w, "∨") || !strcmp(w, "あるいは") || !strcmp(w, "もしくは")) { *id = BI_OR; *prec = 1; return 1; }
    if (!strcmp(w, "∧") || !strcmp(w, "とともに") || !strcmp(w, "および")) { *id = BI_AND; *prec = 2; return 1; }
    if (!strcmp(w, "＝") || !strcmp(w, "=") || !strcmp(w, "ひとしい") || !strcmp(w, "おなじ")) { *id = BI_EQ; *prec = 3; return 1; }
    if (!strcmp(w, "＜") || !strcmp(w, "<") || !strcmp(w, "ちいさい")) { *id = BI_LT; *prec = 3; return 1; }
    if (!strcmp(w, "＞") || !strcmp(w, ">") || !strcmp(w, "おおきい")) { *id = BI_GT; *prec = 3; return 1; }
    if (!strcmp(w, "＋") || !strcmp(w, "+")) { *id = BI_ADD; *prec = 4; return 1; }
    if (!strcmp(w, "−") || !strcmp(w, "－") || !strcmp(w, "-")) { *id = BI_SUB; *prec = 4; return 1; }
    if (!strcmp(w, "×") || !strcmp(w, "*")) { *id = BI_MUL; *prec = 5; return 1; }
    if (!strcmp(w, "÷") || !strcmp(w, "/")) { *id = BI_DIV; *prec = 5; return 1; }
    if (!strcmp(w, "％") || !strcmp(w, "%")) { *id = BI_MOD; *prec = 5; return 1; }
    return 0;
}

/* =============================== 構文解析 =============================== */

typedef struct {
    EnTok *t;
    int n;
    int i;
    char err[700];
    int bad;
    int to_chain;     /* 「A と B …」の要素を読んでいる最中か */
} EnP;

static void en_pfail(EnP *p, int code, int line, const char *fmt, ...) {
    char msg[420];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (!p->bad) snprintf(p->err, sizeof p->err, "縁切れ E-縁%02d: %d 行目: %s", code, line, msg);
    p->bad = 1;
}

static int en_line_end(EnP *p, int from) {
    int i = from;
    while (i < p->n && p->t[i].k != TK_EOL && p->t[i].k != TK_EOF) i++;
    return i;
}

static int en_p_match(EnP *p, int lb) {
    int depth = 0;
    for (int i = lb; i < p->n; i++) {
        TK k = p->t[i].k;
        if (k == TK_EOF) break;
        if (k == TK_LP || k == TK_LB || k == TK_LC) depth++;
        else if (k == TK_RP || k == TK_RB || k == TK_RC) {
            depth--;
            if (depth == 0) return i;
        }
    }
    return -1;
}

static EnAst *en_p_expr(EnP *p, int end);
static EnAst *en_p_primary(EnP *p, int end);

static EnAst *en_ast_builtin(int id, int mark, int line, const char *w) {
    EnAst *a = en_ast_new(A_BUILTIN, line);
    a->bi = id;
    a->mark = mark;
    a->s = gm_dup(w ? w : "");
    return a;
}

static EnAst *en_ast_ident(const char *s, int line) {
    EnAst *a = en_ast_new(A_IDENT, line);
    a->s = gm_dup(s);
    return a;
}

static EnAst *en_p_ident_or_call0(EnP *p, int end) {
    EnTok *t = &p->t[p->i];
    const char *w = t->s;
    if (!w) { en_pfail(p, 20, t->line, "読めない語があります"); return NULL; }
    if (en_is_reserved(w)) {
        en_pfail(p, 20, t->line, "「%s」は式の頭には置けません", w);
        return NULL;
    }
    if (!strcmp(w, "むえん") || !strcmp(w, "無縁")) { p->i++; return en_ast_new(A_NIL, t->line); }
    if (!strcmp(w, "まこと") || !strcmp(w, "ほんとう") || !strcmp(w, "○")) {
        p->i++;
        EnAst *a = en_ast_new(A_BOOL, t->line);
        a->b = 1;
        return a;
    }
    if (!strcmp(w, "いつわり") || !strcmp(w, "うそ") || !strcmp(w, "×")) {
        p->i++;
        EnAst *a = en_ast_new(A_BOOL, t->line);
        a->b = 0;
        return a;
    }
    if (!strcmp(w, "¬") || !strcmp(w, "ことならず") || !strcmp(w, "にあらず")) {
        p->i++;
        EnAst *x = en_p_primary(p, end);
        if (!x) return NULL;
        EnAst *a = en_ast_builtin(BI_NOT, MK_PREFIX, t->line, w);
        en_ast_push(a, x);
        return a;
    }
    {
        int id = en_bi_lookup(w);
        if (id >= 0) {
            int amin, amax;
            en_bi_arity(id, &amin, &amax);
            if (amin == 0) {
                p->i++;
                if (amax == 0) return en_ast_builtin(id, MK_WO, t->line, w);
                return en_ast_builtin(id, MK_PREFIX, t->line, w);
            }
            if (amin == 1 && amax == 1 && p->i + 1 < end) {
                TK nk = p->t[p->i + 1].k;
                int starts = (nk == TK_NUM || nk == TK_STR || nk == TK_LP || nk == TK_LB ||
                              nk == TK_LC || nk == TK_WORD);
                if (starts) {
                    if (nk == TK_WORD && en_is_reserved(p->t[p->i + 1].s)) starts = 0;
                }
                if (starts) {
                    p->i++;
                    EnAst *arg = en_p_primary(p, end);
                    if (!arg) return NULL;
                    EnAst *a = en_ast_builtin(id, MK_PREFIX, t->line, w);
                    en_ast_push(a, arg);
                    return a;
                }
            }
        }
    }
    p->i++;
    return en_ast_ident(w, t->line);
}

static EnAst *en_p_primary(EnP *p, int end) {
    if (p->i >= end) {
        int line = (p->i > 0) ? p->t[p->i - 1].line : 1;
        en_pfail(p, 20, line, "式が途中で終わっています");
        return NULL;
    }
    EnTok *t = &p->t[p->i];
    if (t->k == TK_NUM) {
        p->i++;
        EnAst *a = en_ast_new(A_NUM, t->line);
        a->fx = t->fx;
        return a;
    }
    if (t->k == TK_STR) {
        p->i++;
        EnAst *a = en_ast_new(A_STR, t->line);
        a->s = gm_dup(t->s ? t->s : "");
        return a;
    }
    if (t->k == TK_LP) {
        int close = en_p_match(p, p->i);
        if (close < 0 || close > end) { en_pfail(p, 20, t->line, "「（」が閉じていません"); return NULL; }
        p->i++;
        int save_to = p->to_chain;
        p->to_chain = 0;
        EnAst *e = en_p_expr(p, close);
        p->to_chain = save_to;
        if (!e) return NULL;
        if (p->i != close) { en_pfail(p, 20, t->line, "「（…）」の中に読めない語が残っています"); en_ast_free(e); return NULL; }
        p->i = close + 1;
        return e;
    }
    if (t->k == TK_LB) {
        int close = en_p_match(p, p->i);
        if (close < 0 || close > end) { en_pfail(p, 20, t->line, "「［」が閉じていません"); return NULL; }
        EnAst *a = en_ast_new(A_ARR, t->line);
        int idx = p->i + 1;
        while (idx < close) {
            if (p->t[idx].k == TK_COMMA) { idx++; continue; }
            int e2 = idx;
            int d = 0;
            while (e2 < close) {
                TK k = p->t[e2].k;
                if (k == TK_LP || k == TK_LB || k == TK_LC) d++;
                else if (k == TK_RP || k == TK_RB || k == TK_RC) {
                    if (d == 0) break;
                    d--;
                } else if (k == TK_COMMA && d == 0) break;
                e2++;
            }
            p->i = idx;
            int save_to = p->to_chain;
            p->to_chain = 0;
            EnAst *e = en_p_expr(p, e2);
            p->to_chain = save_to;
            if (!e) { en_ast_free(a); return NULL; }
            if (p->i != e2) {
                en_pfail(p, 20, p->t[p->i].line, "並びの中の式が読めません");
                en_ast_free(a);
                return NULL;
            }
            en_ast_push(a, e);
            idx = e2;
        }
        p->i = close + 1;
        return a;
    }
    if (t->k == TK_LC) {
        int close = en_p_match(p, p->i);
        if (close < 0 || close > end) { en_pfail(p, 20, t->line, "「｛」が閉じていません"); return NULL; }
        EnAst *a = en_ast_new(A_MAP, t->line);
        int idx = p->i + 1;
        while (idx < close) {
            if (p->t[idx].k == TK_COMMA) { idx++; continue; }
            if (p->t[idx].k != TK_STR) {
                en_pfail(p, 20, p->t[idx].line, "連想の鍵は 「…」 で書きます");
                en_ast_free(a);
                return NULL;
            }
            char *key = gm_dup(p->t[idx].s ? p->t[idx].s : "");
            int j = idx + 1;
            if (j >= close || p->t[j].k != TK_COLON) {
                en_pfail(p, 20, p->t[idx].line, "連想は 「鍵」：値 の形で書きます");
                free(key);
                en_ast_free(a);
                return NULL;
            }
            j++;
            int e2 = j;
            int d = 0;
            while (e2 < close) {
                TK k = p->t[e2].k;
                if (k == TK_LP || k == TK_LB || k == TK_LC) d++;
                else if (k == TK_RP || k == TK_RB || k == TK_RC) {
                    if (d == 0) break;
                    d--;
                } else if (k == TK_COMMA && d == 0) break;
                e2++;
            }
            p->i = j;
            int save_to2 = p->to_chain;
            p->to_chain = 0;
            EnAst *e = en_p_expr(p, e2);
            p->to_chain = save_to2;
            if (!e) { free(key); en_ast_free(a); return NULL; }
            if (p->i != e2) {
                en_pfail(p, 20, p->t[p->i].line, "連想の中の式が読めません");
                free(key);
                en_ast_free(a);
                return NULL;
            }
            en_ast_key(a, key);
            en_ast_push(a, e);
            free(key);
            idx = e2;
        }
        p->i = close + 1;
        return a;
    }
    if (t->k == TK_WORD) return en_p_ident_or_call0(p, end);
    en_pfail(p, 20, t->line, "ここに式は置けません");
    return NULL;
}

/* 後置の繋ぎ（と／から／を／に）と中置きをまとめて読む */
static EnAst *en_p_binary(EnP *p, int end, int minprec);

static EnAst *en_p_unary(EnP *p, int end) {
    EnAst *left = en_p_primary(p, end);
    if (!left) return NULL;
    for (;;) {
        if (p->i >= end) break;
        EnTok *t = &p->t[p->i];
        if (t->k != TK_WORD) break;
        const char *w = t->s;
        if (!strcmp(w, "と")) {
            if (p->to_chain) break;   /* 連ねている最中は外側が「と」を読む */
            EnAst *args[EN_MAXARGS];
            int na = 0;
            args[na++] = left;
            int ok = 1;
            while (p->i < end && en_w(&p->t[p->i], "と")) {
                p->i++;
                if (p->i >= end) { en_pfail(p, 20, t->line, "「と」の後に値がありません"); ok = 0; break; }
                EnAst *a;
                {
                    int save_to = p->to_chain;
                    p->to_chain = 1;
                    a = en_p_binary(p, end, 1);
                    p->to_chain = save_to;
                }
                if (!a) { ok = 0; break; }
                if (na >= EN_MAXARGS) { en_pfail(p, 20, t->line, "値が多すぎます"); en_ast_free(a); ok = 0; break; }
                args[na++] = a;
            }
            if (!ok) {
                for (int k = 0; k < na; k++) en_ast_free(args[k]);
                return NULL;
            }
            if (p->i >= end || !en_w(&p->t[p->i], "を")) {
                en_pfail(p, 20, t->line, "「…と…」の後は 「を 動詞」 で結びます");
                for (int k = 0; k < na; k++) en_ast_free(args[k]);
                return NULL;
            }
            p->i++;
            if (p->i >= end) {
                en_pfail(p, 20, t->line, "「を」の後に動詞がありません");
                for (int k = 0; k < na; k++) en_ast_free(args[k]);
                return NULL;
            }
            EnTok *vt = &p->t[p->i];
            if (vt->k == TK_WORD) {
                int id = en_bi_lookup(vt->s);
                if (id >= 0) {
                    p->i++;
                    EnAst *call = en_ast_builtin(id, MK_TO, vt->line, vt->s);
                    for (int k = 0; k < na; k++) en_ast_push(call, args[k]);
                    left = call;
                    continue;
                }
                /* 値を 名前 に よぶ（複数引数版） */
                {
                    EnAst *callee = en_ast_ident(vt->s, vt->line);
                    p->i++;
                    if (p->i < end && en_w(&p->t[p->i], "に")) {
                        p->i++;
                        if (p->i < end && p->t[p->i].k == TK_WORD && en_is_call_verb(p->t[p->i].s)) {
                            p->i++;
                            EnAst *call = en_ast_new(A_CALL, vt->line);
                            en_ast_push(call, callee);
                            for (int k = 0; k < na; k++) en_ast_push(call, args[k]);
                            left = call;
                            continue;
                        }
                    }
                    en_pfail(p, 20, vt->line, "「… を %s に よぶ」 の形で呼びます", vt->s);
                    en_ast_free(callee);
                    for (int k = 0; k < na; k++) en_ast_free(args[k]);
                    return NULL;
                }
            }
            en_pfail(p, 20, vt->line, "「を」の後に動詞がありません");
            for (int k = 0; k < na; k++) en_ast_free(args[k]);
            return NULL;
        }
        if (!strcmp(w, "から")) {
            p->i++;
            EnAst *rhs = en_p_primary(p, end);
            if (!rhs) { en_ast_free(left); return NULL; }
            if (p->i >= end || !en_w(&p->t[p->i], "を")) {
                en_pfail(p, 20, t->line, "「… から …」の後は 「を 動詞」 で結びます");
                en_ast_free(rhs);
                en_ast_free(left);
                return NULL;
            }
            p->i++;
            if (p->i >= end || p->t[p->i].k != TK_WORD) {
                en_pfail(p, 20, t->line, "「を」の後に動詞がありません");
                en_ast_free(rhs);
                en_ast_free(left);
                return NULL;
            }
            EnTok *vt = &p->t[p->i];
            int id = en_bi_lookup(vt->s);
            if (id < 0) {
                en_pfail(p, 20, vt->line, "「%s」という動詞は知りません", vt->s ? vt->s : "?");
                en_ast_free(rhs);
                en_ast_free(left);
                return NULL;
            }
            p->i++;
            EnAst *call = en_ast_builtin(id, MK_FROM, vt->line, vt->s);
            en_ast_push(call, left);
            en_ast_push(call, rhs);
            left = call;
            continue;
        }
        if (!strcmp(w, "を") || !strcmp(w, "に")) {
            /* 文の後置（を 名前 に たのむ／を もどす 等）は en_p_suffix が読む */
            break;
        }
        break;
    }
    return left;
}

/* 式の後ろに付く後置（を 名前 に 〜／を 動詞／に よぶ 等）を読む。
 * ここは「式ひとつ分」の外側（文・括弧の中・並びの要素）でだけ呼ぶ。 */
static EnAst *en_p_suffix(EnP *p, int end, EnAst *left) {
    for (;;) {
        if (p->i >= end || p->t[p->i].k != TK_WORD) break;
        EnTok *t = &p->t[p->i];
        const char *w = t->s;
        if (!strcmp(w, "に")) {
            /* 式 に よぶ（引数なし） */
            if (p->i + 1 < end && p->t[p->i + 1].k == TK_WORD && en_is_call_verb(p->t[p->i + 1].s)) {
                p->i += 2;
                EnAst *call0 = en_ast_new(A_CALL, t->line);
                en_ast_push(call0, left);
                left = call0;
                continue;
            }
            /* 式 に 引数 を よぶ */
            {
                int st = p->i + 1;
                int cand = -1, d = 0;
                for (int j = st; j < end; j++) {
                    TK k = p->t[j].k;
                    if (k == TK_LP || k == TK_LB || k == TK_LC) d++;
                    else if (k == TK_RP || k == TK_RB || k == TK_RC) d--;
                    else if (d == 0 && k == TK_WORD && !strcmp(p->t[j].s, "を") &&
                             j + 1 < end && p->t[j + 1].k == TK_WORD && en_is_call_verb(p->t[j + 1].s)) {
                        cand = j;
                        break;
                    }
                }
                if (cand > st) {
                    p->i = st;
                    EnAst *args[EN_MAXARGS];
                    int na = 0, ok = 1;
                    for (;;) {
                        if (p->i >= cand) { en_pfail(p, 20, t->line, "「に」の後に引数がありません"); ok = 0; break; }
                        EnAst *a;
                        {
                            int save_to = p->to_chain;
                            p->to_chain = 1;
                            a = en_p_binary(p, cand, 1);
                            p->to_chain = save_to;
                        }
                        if (!a) { ok = 0; break; }
                        if (na >= EN_MAXARGS) { en_pfail(p, 20, t->line, "引数が多すぎます"); en_ast_free(a); ok = 0; break; }
                        args[na++] = a;
                        if (p->i < cand && en_w(&p->t[p->i], "と")) { p->i++; continue; }
                        break;
                    }
                    if (ok && p->i == cand) {
                        EnAst *call = en_ast_new(A_CALL, t->line);
                        en_ast_push(call, left);
                        for (int k = 0; k < na; k++) en_ast_push(call, args[k]);
                        p->i = cand + 2;
                        left = call;
                        continue;
                    }
                    for (int k = 0; k < na; k++) en_ast_free(args[k]);
                    if (!ok) { en_ast_free(left); return NULL; }
                }
            }
            break;
        }
        if (strcmp(w, "を")) break;
        if (p->i + 1 >= end) break;
        EnTok *nt = &p->t[p->i + 1];
        if (nt->k == TK_WORD) {
            if (en_is_ret_verb(nt->s) || en_is_end_verb(nt->s)) break;
            /* を 名前 に <動詞> */
            if (p->i + 3 < end && p->t[p->i + 2].k == TK_WORD && !strcmp(p->t[p->i + 2].s, "に") &&
                p->t[p->i + 3].k == TK_WORD) {
                const char *v = p->t[p->i + 3].s;
                if (en_is_bind_verb(v)) {
                    EnAst *b = en_ast_new(A_BIND, p->t[p->i + 3].line);
                    b->s = gm_dup(nt->s);
                    b->b = (!strcmp(v, "むすぶ") || !strcmp(v, "つなぐ")) ? 1 : 0;
                    en_ast_push(b, left);
                    p->i += 4;
                    left = b;
                    continue;
                }
                if (en_is_save_verb(v)) {
                    EnAst *sv = en_ast_new(A_SAVE, p->t[p->i + 3].line);
                    en_ast_push(sv, left);
                    en_ast_push(sv, en_ast_ident(nt->s, nt->line));
                    p->i += 4;
                    left = sv;
                    continue;
                }
                if (en_is_call_verb(v)) {
                    EnAst *call = en_ast_new(A_CALL, p->t[p->i + 3].line);
                    en_ast_push(call, en_ast_ident(nt->s, nt->line));
                    en_ast_push(call, left);
                    p->i += 4;
                    left = call;
                    continue;
                }
            }
            /* を <動詞>（組込 1 引数） / を よぶ（引数なし呼び出し） */
            if (en_is_call_verb(nt->s)) {
                p->i += 2;
                EnAst *call = en_ast_new(A_CALL, nt->line);
                en_ast_push(call, left);
                left = call;
                continue;
            }
            {
                int id = en_bi_lookup(nt->s);
                if (id >= 0) {
                    int amin = 0, amax = 0;
                    en_bi_arity(id, &amin, &amax);
                    if (amax < 0 || amax >= 1) {
                        p->i += 2;
                        EnAst *call = en_ast_builtin(id, MK_WO, nt->line, nt->s);
                        en_ast_push(call, left);
                        left = call;
                        continue;
                    }
                }
            }
        }
        /* を <値> に <動詞> — 値が対象、左が引数 */
        {
            int save = p->i;
            p->i++;
            EnAst *x = en_p_primary(p, end);
            if (!x) { en_ast_free(left); return NULL; }
            if (p->i < end && en_w(&p->t[p->i], "に") && p->i + 1 < end &&
                p->t[p->i + 1].k == TK_WORD) {
                p->i++;
                EnTok *vt = &p->t[p->i];
                p->i++;
                int handled = 0;
                if (en_is_call_verb(vt->s)) {
                    EnAst *call = en_ast_new(A_CALL, vt->line);
                    en_ast_push(call, x);
                    en_ast_push(call, left);
                    left = call;
                    handled = 1;
                } else if (en_is_bind_verb(vt->s)) {
                    if (x->k == A_IDENT) {
                        EnAst *b = en_ast_new(A_BIND, vt->line);
                        b->s = gm_dup(x->s);
                        b->b = (!strcmp(vt->s, "むすぶ") || !strcmp(vt->s, "つなぐ")) ? 1 : 0;
                        en_ast_push(b, left);
                        left = b;
                        handled = 1;
                        en_ast_free(x);
                        x = NULL;
                    }
                } else if (en_is_save_verb(vt->s)) {
                    EnAst *sv = en_ast_new(A_SAVE, vt->line);
                    en_ast_push(sv, left);
                    en_ast_push(sv, x);
                    left = sv;
                    handled = 1;
                    x = NULL;
                } else {
                    int bid = en_bi_lookup(vt->s);
                    if (bid >= 0) {
                        EnAst *call = en_ast_builtin(bid, MK_DE, vt->line, vt->s);
                        en_ast_push(call, x);
                        en_ast_push(call, left);
                        left = call;
                        handled = 1;
                        x = NULL;
                    }
                }
                if (handled) { if (x) en_ast_free(x); continue; }
                en_pfail(p, 20, vt->line, "「を … に %s」の形は分かりません", vt->s ? vt->s : "?");
                en_ast_free(x);
                en_ast_free(left);
                return NULL;
            }
            if (p->i < end && en_w(&p->t[p->i], "で") && p->i + 1 < end && p->t[p->i + 1].k == TK_WORD) {
                p->i++;
                EnTok *vt = &p->t[p->i];
                p->i++;
                int id = en_bi_lookup(vt->s);
                if (id >= 0) {
                    EnAst *call = en_ast_builtin(id, MK_DE, vt->line, vt->s);
                    en_ast_push(call, left);
                    en_ast_push(call, x);
                    left = call;
                    continue;
                }
            }
            en_pfail(p, 20, p->t[save].line, "「を」の後は 「名前 に 動詞」 か 「値 で 動詞」 です");
            en_ast_free(x);
            en_ast_free(left);
            return NULL;
        }
    }
    return left;
}

static EnAst *en_p_binary(EnP *p, int end, int minprec) {
    EnAst *left = en_p_unary(p, end);
    if (!left) return NULL;
    for (;;) {
        if (p->i >= end || p->t[p->i].k != TK_WORD) break;
        int id = 0, prec = 0;
        if (!en_infix_of(p->t[p->i].s, &id, &prec)) break;
        if (prec < minprec) break;
        EnTok *ot = &p->t[p->i];
        p->i++;
        EnAst *right = en_p_binary(p, end, prec + 1);
        if (!right) { en_ast_free(left); return NULL; }
        EnAst *call = en_ast_builtin(id, MK_INFIX, ot->line, ot->s);
        en_ast_push(call, left);
        en_ast_push(call, right);
        left = call;
    }
    return left;
}

static EnAst *en_p_expr(EnP *p, int end) {
    EnAst *e = en_p_binary(p, end, 1);
    if (!e) return NULL;
    return en_p_suffix(p, end, e);
}

/* ---- ブロック ---- */

static int en_p_at_block_end(EnP *p) {
    int i = p->i;
    if (i >= p->n || p->t[i].k != TK_WORD) return 0;
    if (!strcmp(p->t[i].s, "を")) {
        if (i + 1 < p->n && p->t[i + 1].k == TK_WORD && en_is_end_verb(p->t[i + 1].s)) {
            int j = i + 2;
            return j >= p->n || p->t[j].k == TK_EOL || p->t[j].k == TK_EOF;
        }
        return 0;
    }
    if (en_is_end_verb(p->t[i].s)) {
        int j = i + 1;
        return j >= p->n || p->t[j].k == TK_EOL || p->t[j].k == TK_EOF;
    }
    return 0;
}

static void en_p_take_block_end(EnP *p) {
    if (p->i < p->n && en_w(&p->t[p->i], "を")) p->i++;
    if (p->i < p->n) p->i++;
    while (p->i < p->n && p->t[p->i].k == TK_EOL) p->i++;
}

static int en_p_at_else(EnP *p) {
    if (p->i >= p->n || p->t[p->i].k != TK_WORD) return 0;
    if (!en_is_else_word(p->t[p->i].s)) return 0;
    int j = p->i + 1;
    return j >= p->n || p->t[j].k == TK_EOL || p->t[j].k == TK_EOF;
}

static void en_p_take_else(EnP *p) {
    p->i++;
    while (p->i < p->n && p->t[p->i].k == TK_EOL) p->i++;
}

static EnAst *en_p_stmt(EnP *p);

static EnAst *en_p_block(EnP *p, int stop_else, int *closed) {
    int line = (p->i < p->n) ? p->t[p->i].line : 1;
    EnAst *blk = en_ast_new(A_BLOCK, line);
    *closed = 0;
    for (;;) {
        while (p->i < p->n && p->t[p->i].k == TK_EOL) p->i++;
        if (p->i >= p->n || p->t[p->i].k == TK_EOF) break;
        if (en_p_at_block_end(p)) { en_p_take_block_end(p); *closed = 1; break; }
        if (stop_else && en_p_at_else(p)) break;
        EnAst *s = en_p_stmt(p);
        if (!s) { en_ast_free(blk); return NULL; }
        en_ast_push(blk, s);
    }
    return blk;
}

/* ---- かりに ---- */

static int en_if_cmp(const char *ending) {
    /* 0=真偽  BI_EQ/BI_LT/BI_GT/BI_NE   -1=不明 */
    char base[80];
    size_t n = strlen(ending);
    snprintf(base, sizeof base, "%s", ending);
    size_t bl = strlen(base);
    if (bl >= 3 * 3 && strcmp(base + bl - 9, "ければ") == 0) { base[bl - 9] = 0; }
    else if (bl >= 3 * 3 && strcmp(base + bl - 9, "ならば") == 0) { base[bl - 9] = 0; }
    else if (bl >= 3 * 2 && strcmp(base + bl - 6, "なら") == 0) { base[bl - 6] = 0; }
    else return -1;
    if (!base[0]) return 0;
    if (strstr(base, "ひとし") || strstr(base, "おなじ") || strstr(base, "おんなじ") ||
        !strcmp(base, "＝") || !strcmp(base, "=")) return BI_EQ;
    if (strstr(base, "ちが") || strstr(base, "ことな") || !strcmp(base, "≠")) return BI_EQ + 100; /* 不一致 */
    if (strstr(base, "ちいさ") || strstr(base, "ひく") || !strcmp(base, "＜") || !strcmp(base, "<")) return BI_LT;
    if (strstr(base, "おおき") || strstr(base, "たか") || !strcmp(base, "＞") || !strcmp(base, ">")) return BI_GT;
    return -1;
}

static EnAst *en_p_if(EnP *p, int i0, int end) {
    int L = end - 1;
    if (L <= i0 || p->t[L].k != TK_WORD) {
        en_pfail(p, 20, p->t[i0].line, "「もし」の条件が読めません");
        return NULL;
    }
    int cmp = en_if_cmp(p->t[L].s);
    if (cmp < 0) {
        en_pfail(p, 20, p->t[L].line, "条件の終わり方「%s」が分かりません", p->t[L].s);
        return NULL;
    }
    int g = -1;
    for (int k = i0 + 1; k < L; k++)
        if (p->t[k].k == TK_WORD && (!strcmp(p->t[k].s, "が") || !strcmp(p->t[k].s, "は"))) { g = k; break; }
    EnAst *cond = NULL;
    if (g >= 0) {
        int e1b = i0 + 1, e1e = g, e2b = g + 1, e2e = L;
        if (e2e > e2b && p->t[e2e - 1].k == TK_WORD && !strcmp(p->t[e2e - 1].s, "と")) e2e--;
        if (e1e <= e1b || e2e <= e2b) {
            en_pfail(p, 20, p->t[i0].line, "「かりに 〜 が 〜 と …」の形で書きます");
            return NULL;
        }
        p->i = e1b;
        EnAst *x = en_p_expr(p, e1e);
        if (!x) return NULL;
        if (p->i != e1e) { en_pfail(p, 20, p->t[p->i].line, "条件の左側が読めません"); en_ast_free(x); return NULL; }
        p->i = e2b;
        EnAst *y = en_p_expr(p, e2e);
        if (!y) { en_ast_free(x); return NULL; }
        if (p->i != e2e) { en_pfail(p, 20, p->t[p->i].line, "条件の右側が読めません"); en_ast_free(x); en_ast_free(y); return NULL; }
        int id = (cmp == 0) ? BI_EQ : cmp;
        if (id == BI_EQ + 100) {
            /* 不一致は 否定(等しい) で表す */
            EnAst *eq = en_ast_builtin(BI_EQ, MK_INFIX, p->t[i0].line, "ひとしい");
            en_ast_push(eq, x);
            en_ast_push(eq, y);
            cond = en_ast_builtin(BI_NOT, MK_PREFIX, p->t[i0].line, "でない");
            en_ast_push(cond, eq);
        } else {
            cond = en_ast_builtin(id, MK_INFIX, p->t[i0].line, "ひとしい");
            en_ast_push(cond, x);
            en_ast_push(cond, y);
        }
    } else {
        if (cmp != 0) {
            en_pfail(p, 20, p->t[i0].line, "「が／は」の無い条件は 「かりに 式 なら」 の形にします");
            return NULL;
        }
        p->i = i0 + 1;
        cond = en_p_expr(p, L);
        if (!cond) return NULL;
        if (p->i != L) { en_pfail(p, 20, p->t[p->i].line, "条件が読めません"); en_ast_free(cond); return NULL; }
    }
    p->i = end + 1;
    int closed = 0;
    EnAst *thenb = en_p_block(p, 1, &closed);
    if (!thenb) { en_ast_free(cond); return NULL; }
    EnAst *elseb = NULL;
    if (en_p_at_else(p)) {
        en_p_take_else(p);
        int c2 = 0;
        elseb = en_p_block(p, 0, &c2);
        if (!elseb) { en_ast_free(cond); en_ast_free(thenb); return NULL; }
        if (!c2) {
            en_pfail(p, 20, p->t[i0].line, "「ちがえば」の句が 「を おわる」 で閉じていません");
            en_ast_free(cond);
            en_ast_free(thenb);
            en_ast_free(elseb);
            return NULL;
        }
    } else if (!closed) {
        en_pfail(p, 20, p->t[i0].line, "「もし」の句が 「を おわる」 で閉じていません");
        en_ast_free(cond);
        en_ast_free(thenb);
        return NULL;
    }
    EnAst *a = en_ast_new(A_IF, p->t[i0].line);
    en_ast_push(a, cond);
    en_ast_push(a, thenb);
    if (elseb) en_ast_push(a, elseb);
    return a;
}

/* ---- 繰り返し ---- */

static EnAst *en_p_loop(EnP *p, int i0, int end) {
    int kr = -1, km = -1, kk = -1;
    for (int k = i0; k < end - 1; k++) {
        if (p->t[k].k != TK_WORD) continue;
        if (!strcmp(p->t[k].s, "から") && kr < 0) kr = k;
        else if (!strcmp(p->t[k].s, "まで") && km < 0) km = k;
        else if (!strcmp(p->t[k].s, "かい") && kk < 0) kk = k;
    }
    EnAst *lp = en_ast_new(A_LOOP, p->t[i0].line);
    int ok = 1;
    if (kr >= 0 && km > kr) {
        lp->s = gm_dup("範囲");
        p->i = i0;
        EnAst *from = en_p_expr(p, kr);
        if (!from) ok = 0;
        else if (p->i != kr) { en_pfail(p, 20, p->t[p->i].line, "繰り返しの始まりが読めません"); en_ast_free(from); ok = 0; }
        else en_ast_push(lp, from);
        if (ok) {
            p->i = kr + 1;
            EnAst *to = en_p_expr(p, km);
            if (!to) ok = 0;
            else if (p->i != km) { en_pfail(p, 20, p->t[p->i].line, "繰り返しの終わりが読めません"); en_ast_free(to); ok = 0; }
            else en_ast_push(lp, to);
        }
    } else if (kk >= 0) {
        lp->s = gm_dup("回数");
        p->i = i0;
        EnAst *cnt = en_p_expr(p, kk);
        if (!cnt) ok = 0;
        else if (p->i != kk) { en_pfail(p, 20, p->t[p->i].line, "繰り返しの回数が読めません"); en_ast_free(cnt); ok = 0; }
        else en_ast_push(lp, cnt);
    } else if (end - 2 > i0 && en_w(&p->t[end - 2], "を")) {
        lp->s = gm_dup("並び");
        p->i = i0;
        EnAst *src = en_p_expr(p, end - 2);
        if (!src) ok = 0;
        else if (p->i != end - 2) { en_pfail(p, 20, p->t[p->i].line, "巡る並びが読めません"); en_ast_free(src); ok = 0; }
        else en_ast_push(lp, src);
    } else {
        en_pfail(p, 20, p->t[i0].line, "繰り返しは 「回数 かい くりかえす」／「A から B まで めぐる」／「並び を かさねる」");
        ok = 0;
    }
    if (!ok) { en_ast_free(lp); return NULL; }
    p->i = end + 1;
    int closed = 0;
    EnAst *body = en_p_block(p, 0, &closed);
    if (!body) { en_ast_free(lp); return NULL; }
    if (!closed) {
        en_pfail(p, 20, p->t[i0].line, "繰り返しの句が 「を おわる」 で閉じていません");
        en_ast_free(lp);
        en_ast_free(body);
        return NULL;
    }
    en_ast_push(lp, body);
    return lp;
}

/* ---- 関数定義 ---- */

static EnAst *en_p_def(EnP *p, int i0, int end) {
    if (end - i0 < 3) {
        en_pfail(p, 20, p->t[i0].line, "関数定義は 「つくる 名前 に 引数 を しつらえる」 です");
        return NULL;
    }
    if (p->t[i0 + 1].k != TK_WORD) {
        en_pfail(p, 20, p->t[i0].line, "関数の名前がありません");
        return NULL;
    }
    if (p->t[end - 1].k != TK_WORD || !en_is_def_word(p->t[end - 1].s)) {
        en_pfail(p, 20, p->t[i0].line, "関数定義は 「… を つくる」 で閉じます");
        return NULL;
    }
    EnAst *d = en_ast_new(A_DEF, p->t[i0].line);
    d->s = gm_dup(p->t[i0 + 1].s);
    int k = i0 + 2;
    if (k < end - 1 && p->t[k].k == TK_WORD &&
        (!strcmp(p->t[k].s, "に") || !strcmp(p->t[k].s, "を"))) k++;
    for (; k < end - 1; k++) {
        if (p->t[k].k != TK_WORD) {
            en_pfail(p, 20, p->t[k].line, "引数の名前が読めません");
            en_ast_free(d);
            return NULL;
        }
        if (!strcmp(p->t[k].s, "と") || !strcmp(p->t[k].s, "を") || !strcmp(p->t[k].s, "に") ||
            !strcmp(p->t[k].s, "、") || !strcmp(p->t[k].s, "，")) continue;
        en_ast_key(d, p->t[k].s);
    }
    p->i = end + 1;
    int closed = 0;
    EnAst *body = en_p_block(p, 0, &closed);
    if (!body) { en_ast_free(d); return NULL; }
    if (!closed) {
        en_pfail(p, 20, p->t[i0].line, "関数 「%s」 の句が 「を おわる」 で閉じていません", d->s);
        en_ast_free(d);
        en_ast_free(body);
        return NULL;
    }
    for (int i = 0; i < body->n; i++) en_ast_push(d, body->it[i]);
    body->n = 0;
    en_ast_free(body);
    return d;
}

/* ---- 文 ---- */

static EnAst *en_p_stmt(EnP *p) {
    int i0 = p->i;
    int end = en_line_end(p, i0);
    if (end == i0) { p->i = end + 1; return en_ast_new(A_BLOCK, p->t[i0].line); }
    EnTok *t0 = &p->t[i0];
    if (t0->k == TK_WORD) {
        const char *w0 = t0->s;
        if (en_is_def_word(w0)) return en_p_def(p, i0, end);
        if (en_is_if_word(w0)) return en_p_if(p, i0, end);
    }
    if (p->t[end - 1].k == TK_WORD && en_is_loop_verb(p->t[end - 1].s)) return en_p_loop(p, i0, end);
    EnAst *e = en_p_expr(p, end);
    if (!e) return NULL;
    if (p->i < end) {
        if (en_w(&p->t[p->i], "を") && p->i + 2 == end && p->t[p->i + 1].k == TK_WORD &&
            en_is_ret_verb(p->t[p->i + 1].s)) {
            EnAst *r = en_ast_new(A_RET, p->t[p->i].line);
            en_ast_push(r, e);
            p->i = end + 1;
            return r;
        }
        en_pfail(p, 20, p->t[p->i].line, "「%s」の置き場所が分かりません", p->t[p->i].s ? p->t[p->i].s : "?");
        en_ast_free(e);
        return NULL;
    }
    p->i = end + 1;
    return e;
}

static EnAst *en_parse_program(const char *src, char *err, size_t errlen) {
    EnToks toks;
    memset(&toks, 0, sizeof toks);
    if (!en_scan(src, &toks, err, errlen)) {
        en_toks_free(&toks);
        return NULL;
    }
    EnP p;
    memset(&p, 0, sizeof p);
    p.t = toks.t;
    p.n = toks.n;
    EnAst *prog = en_ast_new(A_BLOCK, 1);
    for (;;) {
        while (p.i < p.n && p.t[p.i].k == TK_EOL) p.i++;
        if (p.i >= p.n || p.t[p.i].k == TK_EOF) break;
        if (en_p_at_block_end(&p)) {
            p.i++;
            en_pfail(&p, 20, p.t[p.i - 1].line, "ここに 「を おわる」 は置けません");
            break;
        }
        EnAst *s = en_p_stmt(&p);
        if (!s) break;
        en_ast_push(prog, s);
    }
    if (p.bad) {
        gm_err(err, errlen, "%s", p.err);
        en_ast_free(prog);
        prog = NULL;
    }
    en_toks_free(&toks);
    return prog;
}

/* =============================== 評価 =============================== */

static int en_index_get(EnCtx *c, EnNode *cont, EnNode *key, int line, EnNode **out);
static int en_index_set(EnCtx *c, EnNode *cont, EnNode *key, EnNode *val, int line, EnNode **out);
static int en_store_load(EnCtx *c, const char *key, int line, EnNode **out);
static int en_store_save(EnCtx *c, const char *key, EnNode *val, int line, EnNode **out);
static int en_bi_call(EnCtx *c, int id, int mark, EnNode **args, int n, int line, const char *w, EnNode **out);
static int en_module_invoke(EnCtx *c, const char *rel, const char *fn, EnNode *req, int line, EnNode **out);
static int en_eval(EnCtx *c, EnEnv *env, EnAst *a, EnNode **out);

static int en_store_ready(EnCtx *c) {
    if (c->store_open) return 1;
    char *dir = gm_host_datadir();
    char e[256];
    gm_zero(e, sizeof e);
    gm_store_open(&c->store, dir, e, sizeof e);
    free(dir);
    c->store_open = 1;
    return 1;
}

static int en_store_load(EnCtx *c, const char *key, int line, EnNode **out) {
    en_store_ready(c);
    char e[256];
    gm_zero(e, sizeof e);
    GJ *arr = gm_store_load_all(&c->store, key, e, sizeof e);
    if (!arr) {
        en_fail(c, 30, line, "「%s」を ひらけません（%s）", key, e);
        return 0;
    }
    *out = en_from_gj(arr);
    gj_free(arr);
    return 1;
}

static int en_store_save(EnCtx *c, const char *key, EnNode *val, int line, EnNode **out) {
    en_store_ready(c);
    GJ *g = en_to_gj(val);
    char e[256];
    gm_zero(e, sizeof e);
    int ok = gm_store_save_all(&c->store, key, g, e, sizeof e);
    gj_free(g);
    if (!ok) {
        en_fail(c, 30, line, "「%s」に しまえません（%s）", key, e);
        return 0;
    }
    *out = en_bool(1);
    return 1;
}

static int en_run_block(EnCtx *c, EnEnv *env, EnAst *blk, EnNode **out) {
    EnNode *cur = en_nil();
    if (!blk) { *out = cur; return 1; }
    for (int i = 0; i < blk->n; i++) {
        EnNode *v = NULL;
        if (!en_eval(c, env, blk->it[i], &v)) { en_release(cur); return 0; }
        en_release(cur);
        cur = v;
        if (c->returning) break;
    }
    *out = cur;
    return 1;
}

static int en_call_fn(EnCtx *c, EnNode *fv, EnNode **args, int nargs, int line, EnNode **out) {
    if (!fv || fv->k != EK_FN || !fv->fn) {
        en_fail(c, 40, line, "呼べない値です（手続きではありません）");
        return 0;
    }
    if (c->depth >= EN_MAXDEPTH) {
        en_fail(c, 22, line, "呼び出しが深すぎます（縁が絡まりました）");
        return 0;
    }
    c->depth++;
    int outer_ret = c->returning;
    c->returning = 0;
    EnEnv *e = en_env_new(fv->fn->env ? fv->fn->env : c->global);
    for (int i = 0; i < fv->fn->nparams; i++) {
        if (i < nargs && args[i]) en_env_bind(e, fv->fn->params[i], args[i]);
        else { EnNode *z = en_nil(); en_env_bind_own(e, fv->fn->params[i], z); }
    }
    EnNode *r = NULL;
    int ok = en_run_block(c, e, fv->fn->body, &r);
    en_env_free(e);
    c->returning = outer_ret;
    c->depth--;
    if (!ok) { en_release(r); return 0; }
    *out = r;
    return 1;
}

static int en_eval(EnCtx *c, EnEnv *env, EnAst *a, EnNode **out) {
    *out = NULL;
    if (!a) { *out = en_nil(); return 1; }
    c->line = a->line;
    switch (a->k) {
        case A_NUM: *out = en_num(a->fx); return 1;
        case A_STR: *out = en_str(a->s); return 1;
        case A_BOOL: *out = en_bool(a->b); return 1;
        case A_NIL: *out = en_nil(); return 1;
        case A_IDENT: {
            EnNode *v = en_env_get(env, a->s);
            if (!v) {
                en_fail(c, 1, a->line, "「%s」とは誰のことか分かりません", a->s);
                return 0;
            }
            *out = en_clone(v);
            return 1;
        }
        case A_ARR: {
            EnNode *r = en_arr();
            for (int i = 0; i < a->n; i++) {
                EnNode *v = NULL;
                if (!en_eval(c, env, a->it[i], &v)) { en_release(r); return 0; }
                en_push(r, v);
            }
            *out = r;
            return 1;
        }
        case A_MAP: {
            EnNode *r = en_map();
            for (int i = 0; i < a->n; i++) {
                EnNode *v = NULL;
                if (!en_eval(c, env, a->it[i], &v)) { en_release(r); return 0; }
                en_setkey(r, a->key[i] ? a->key[i] : "", v);
            }
            *out = r;
            return 1;
        }
        case A_BUILTIN: {
            EnNode *args[EN_MAXARGS];
            int n = a->n;
            if (n > EN_MAXARGS) n = EN_MAXARGS;
            for (int i = 0; i < n; i++) {
                if (!en_eval(c, env, a->it[i], &args[i])) {
                    for (int k = 0; k < i; k++) en_release(args[k]);
                    return 0;
                }
            }
            int ok = en_bi_call(c, a->bi, a->mark, args, n, a->line, a->s, out);
            for (int k = 0; k < n; k++) en_release(args[k]);
            return ok;
        }
        case A_CALL: {
            EnNode *fv = NULL;
            if (!en_eval(c, env, a->it[0], &fv)) return 0;
            int n = a->n - 1;
            if (n > EN_MAXARGS) n = EN_MAXARGS;
            EnNode *args[EN_MAXARGS];
            for (int i = 0; i < n; i++) {
                if (!en_eval(c, env, a->it[i + 1], &args[i])) {
                    for (int k = 0; k < i; k++) en_release(args[k]);
                    en_release(fv);
                    return 0;
                }
            }
            int ok = en_call_fn(c, fv, args, n, a->line, out);
            for (int k = 0; k < n; k++) en_release(args[k]);
            en_release(fv);
            return ok;
        }
        case A_BIND: {
            EnNode *v = NULL;
            if (!en_eval(c, env, a->it[0], &v)) return 0;
            EnNode *st = en_clone(v);
            en_release(v);
            if (a->b) {
                free(st->label);
                st->label = gm_dup(a->s);
            }
            en_env_bind_own(env, a->s, en_clone(st));
            *out = st;
            return 1;
        }
        case A_SAVE: {
            EnNode *val = NULL, *key = NULL;
            if (!en_eval(c, env, a->it[0], &val)) return 0;
            if (!en_eval(c, env, a->it[1], &key)) { en_release(val); return 0; }
            char *k = en_text(key);
            int ok = en_store_save(c, k, val, a->line, out);
            free(k);
            en_release(val);
            en_release(key);
            return ok;
        }
        case A_IF: {
            EnNode *cond = NULL;
            if (!en_eval(c, env, a->it[0], &cond)) return 0;
            int t = en_truthy(cond);
            en_release(cond);
            if (t) return en_run_block(c, env, a->it[1], out);
            if (a->n > 2) return en_run_block(c, env, a->it[2], out);
            *out = en_nil();
            return 1;
        }
        case A_LOOP: {
            const char *variant = a->s ? a->s : "";
            EnNode *r = en_nil();
            if (!strcmp(variant, "回数")) {
                EnNode *n = NULL;
                if (!en_eval(c, env, a->it[0], &n)) { en_release(r); return 0; }
                long long cnt = (n->k == EK_NUM) ? n->fx / EN_S : 0;
                en_release(n);
                if (cnt > EN_MAXIT) {
                    en_fail(c, 21, a->line, "繰り返しが多すぎます（%lld 回）", cnt);
                    en_release(r);
                    return 0;
                }
                for (long long k = 1; k <= cnt; k++) {
                    EnNode *iv = en_int(k);
                    en_env_bind_own(env, "かい", iv);
                    EnNode *v = NULL;
                    if (!en_run_block(c, env, a->it[a->n - 1], &v)) { en_release(r); return 0; }
                    en_release(r);
                    r = v;
                    if (c->returning) break;
                }
            } else if (!strcmp(variant, "範囲")) {
                EnNode *fn = NULL, *tn = NULL;
                if (!en_eval(c, env, a->it[0], &fn)) { en_release(r); return 0; }
                if (!en_eval(c, env, a->it[1], &tn)) { en_release(fn); en_release(r); return 0; }
                long long from = (fn->k == EK_NUM) ? fn->fx / EN_S : 0;
                long long to = (tn->k == EK_NUM) ? tn->fx / EN_S : 0;
                en_release(fn);
                en_release(tn);
                if (to - from > EN_MAXIT) {
                    en_fail(c, 21, a->line, "繰り返しが多すぎます");
                    en_release(r);
                    return 0;
                }
                for (long long k = from; k <= to; k++) {
                    EnNode *iv = en_int(k);
                    en_env_bind_own(env, "かい", iv);
                    EnNode *v = NULL;
                    if (!en_run_block(c, env, a->it[a->n - 1], &v)) { en_release(r); return 0; }
                    en_release(r);
                    r = v;
                    if (c->returning) break;
                }
            } else {
                EnNode *src = NULL;
                if (!en_eval(c, env, a->it[0], &src)) { en_release(r); return 0; }
                if (src->k != EK_ARR) {
                    en_fail(c, 3, a->line, "巡れるのは 並び だけです");
                    en_release(src);
                    en_release(r);
                    return 0;
                }
                /* 巡る並びは先に写し取る（本文中で同名を結び直しても崩れないように） */
                EnNode *snap = en_clone(src);
                en_release(src);
                int cnt = snap->n;
                for (int k = 0; k < cnt; k++) {
                    en_env_bind_own(env, "かい", en_clone(snap->it[k]));
                    en_env_bind_own(env, "ばん", en_int((long long)k + 1));
                    EnNode *v = NULL;
                    if (!en_run_block(c, env, a->it[a->n - 1], &v)) { en_release(snap); en_release(r); return 0; }
                    en_release(r);
                    r = v;
                    if (c->returning) break;
                }
                en_release(snap);
            }
            *out = r;
            return 1;
        }
        case A_DEF: {
            EnFn *fn = (EnFn *)calloc(1, sizeof(EnFn));
            if (!fn) exit(9);
            fn->name = gm_dup(a->s);
            fn->nparams = a->nkey;
            fn->params = (char **)calloc((size_t)a->nkey + 1, sizeof(char *));
            for (int i = 0; i < a->nkey; i++) fn->params[i] = gm_dup(a->key[i]);
            fn->body = a;   /* 本体は定義ノードの子ら（AST が所有者） */
            fn->env = c->global ? c->global : env;   /* 手続きは大域の縁を辿る */
            en_pool_add(&c->pool, fn);
            EnNode *fv = en_new(EK_FN);
            fv->fn = fn;
            /* 手続きは大域に結ぶ（どの句で拵えても、縁は全体に通う） */
            en_env_bind_own(fn->env, a->s, en_clone(fv));
            if (env != fn->env) en_env_bind_own(env, a->s, en_clone(fv));
            *out = fv;
            return 1;
        }
        case A_RET: {
            EnNode *v = NULL;
            if (!en_eval(c, env, a->it[0], &v)) return 0;
            *out = v;
            c->returning = 1;
            return 1;
        }
        case A_BLOCK:
            return en_run_block(c, env, a, out);
    }
    *out = en_nil();
    return 1;
}

/* =============================== 組込の実装 =============================== */

static int en_need_num(EnCtx *c, EnNode *v, int line, const char *w, long long *out) {
    if (!v || v->k != EK_NUM) {
        char *t = en_text(v);
        en_fail(c, 3, line, "「%s」は数を求めますが「%s」が来ました", w, t);
        free(t);
        return 0;
    }
    *out = v->fx;
    return 1;
}

static long long en_div_round(long long a, long long b) {
    __int128 num = (__int128)a * (__int128)EN_S;
    __int128 den = (__int128)b;
    int neg = ((num < 0) != (den < 0));
    if (num < 0) num = -num;
    if (den < 0) den = -den;
    __int128 q = num / den;
    __int128 r = num % den;
    if (r * 2 >= den) q++;
    if (q > (__int128)9000000000000LL) q = (__int128)9000000000000LL;
    return (long long)(neg ? -q : q);
}

static long long en_mul_round(long long a, long long b) {
    __int128 p = (__int128)a * (__int128)b;
    int neg = p < 0;
    if (neg) p = -p;
    __int128 q = p / (__int128)EN_S;
    __int128 r = p % (__int128)EN_S;
    if (r * 2 >= (__int128)EN_S) q++;
    if (q > (__int128)9000000000000LL) q = (__int128)9000000000000LL;
    return (long long)(neg ? -q : q);
}

static int en_index_get(EnCtx *c, EnNode *cont, EnNode *key, int line, EnNode **out) {
    if (cont && cont->k == EK_ARR) {
        if (!key || key->k != EK_NUM) {
            en_fail(c, 3, line, "並びから取り出すには数（1 起算）が要ります");
            return 0;
        }
        long long idx = key->fx / EN_S;
        if (key->fx % EN_S != 0 || idx < 1 || idx > cont->n) {
            en_fail(c, 11, line, "添字 %lld は範囲外です（1 〜 %d）", idx, cont->n);
            return 0;
        }
        *out = en_clone(cont->it[idx - 1]);
        return 1;
    }
    if (cont && cont->k == EK_MAP) {
        char *k = en_text(key);
        EnNode *v = en_find(cont, k);
        free(k);
        *out = v ? en_clone(v) : en_nil();
        return 1;
    }
    if (cont && cont->k == EK_STR) {
        if (!key || key->k != EK_NUM) {
            en_fail(c, 3, line, "文字から取り出すには数（1 起算）が要ります");
            return 0;
        }
        long long idx = key->fx / EN_S;
        int n = en_utf8_count(cont->s);
        if (idx < 1 || idx > n) {
            en_fail(c, 11, line, "添字 %lld は範囲外です（1 〜 %d）", idx, n);
            return 0;
        }
        char *ch = en_utf8_at(cont->s, (int)idx);
        *out = en_str(ch);
        free(ch);
        return 1;
    }
    {
        char *t = en_text(cont);
        en_fail(c, 3, line, "「%s」からは取り出せません", t);
        free(t);
        return 0;
    }
}

static int en_index_set(EnCtx *c, EnNode *cont, EnNode *key, EnNode *val, int line, EnNode **out) {
    if (cont && cont->k == EK_ARR) {
        if (!key || key->k != EK_NUM) {
            en_fail(c, 3, line, "並びに入れるには数（1 起算）が要ります");
            return 0;
        }
        long long idx = key->fx / EN_S;
        if (idx < 1 || idx > cont->n) {
            en_fail(c, 11, line, "添字 %lld は範囲外です（1 〜 %d）", idx, cont->n);
            return 0;
        }
        EnNode *r = en_clone(cont);
        en_release(r->it[idx - 1]);
        r->it[idx - 1] = en_clone(val);
        *out = r;
        return 1;
    }
    if (cont && cont->k == EK_MAP) {
        EnNode *r = en_clone(cont);
        char *k = en_text(key);
        en_setkey(r, k, en_clone(val));
        free(k);
        *out = r;
        return 1;
    }
    en_fail(c, 3, line, "ここには入れられません（並び／連想ではありません）");
    return 0;
}

static int en_sort_cmp(const void *pa, const void *pb) {
    const EnNode *a = *(const EnNode *const *)pa;
    const EnNode *b = *(const EnNode *const *)pb;
    if (a->k == EK_NUM && b->k == EK_NUM) return (a->fx < b->fx) ? -1 : (a->fx > b->fx) ? 1 : 0;
    if (a->k == EK_STR && b->k == EK_STR) return strcmp(a->s, b->s);
    return (int)a->k - (int)b->k;
}

static int en_bi_call(EnCtx *c, int id, int mark, EnNode **args, int n, int line, const char *w, EnNode **out) {
    int amin = 0, amax = 0;
    en_bi_arity(id, &amin, &amax);
    if (n < amin || (amax >= 0 && n > amax)) {
        if (amax < 0) en_fail(c, 2, line, "「%s」は %d 個以上の値を求めます（%d 個ありました）", w ? w : "?", amin, n);
        else if (amin == amax) en_fail(c, 2, line, "「%s」は %d 個の値を求めます（%d 個ありました）", w ? w : "?", amin, n);
        else en_fail(c, 2, line, "「%s」は %d〜%d 個の値を求めます（%d 個ありました）", w ? w : "?", amin, amax, n);
        return 0;
    }
    switch (id) {
        case BI_ADD: case BI_SUB: case BI_MUL: case BI_DIV: case BI_MOD: {
            long long x = 0, y = 0;
            if (!en_need_num(c, args[0], line, w, &x)) return 0;
            if (!en_need_num(c, args[1], line, w, &y)) return 0;
            if (id == BI_ADD) { *out = en_num(x + y); return 1; }
            if (id == BI_SUB) { *out = en_num(x - y); return 1; }
            if (id == BI_MUL) { *out = en_num(en_mul_round(x, y)); return 1; }
            if (id == BI_DIV) {
                if (y == 0) { en_fail(c, 7, line, "ゼロで割ろうとしました（縁が切れます）"); return 0; }
                *out = en_num(en_div_round(x, y));
                return 1;
            }
            if (y == 0) { en_fail(c, 7, line, "ゼロで割った余りは求められません"); return 0; }
            *out = en_num(x % y);
            return 1;
        }
        case BI_EQ: *out = en_bool(en_equal(args[0], args[1])); return 1;
        case BI_LT: case BI_GT: {
            int r = 0;
            if (args[0] && args[1] && args[0]->k == EK_NUM && args[1]->k == EK_NUM) {
                r = (args[0]->fx < args[1]->fx) ? -1 : (args[0]->fx > args[1]->fx) ? 1 : 0;
            } else if (args[0] && args[1] && args[0]->k == EK_STR && args[1]->k == EK_STR) {
                r = strcmp(args[0]->s, args[1]->s);
            } else {
                en_fail(c, 3, line, "「%s」は数か文字を求めます", w ? w : "?");
                return 0;
            }
            *out = en_bool(id == BI_LT ? (r < 0) : (r > 0));
            return 1;
        }
        case BI_STR: {
            char *t = en_text(args[0]);
            *out = en_str(t);
            free(t);
            return 1;
        }
        case BI_NUM: {
            if (!args[0]) { *out = en_int(0); return 1; }
            if (args[0]->k == EK_NUM) { *out = en_num(args[0]->fx); return 1; }
            if (args[0]->k == EK_BOOL) { *out = en_int(args[0]->b ? 1 : 0); return 1; }
            if (args[0]->k == EK_STR) {
                long long fx = 0;
                if (!en_word_number(args[0]->s, &fx)) {
                    en_fail(c, 3, line, "「%s」は数を表していません", args[0]->s);
                    return 0;
                }
                *out = en_num(fx);
                return 1;
            }
            en_fail(c, 3, line, "「%s」は数を求めます", w ? w : "?");
            return 0;
        }
        case BI_LEN: {
            if (!args[0]) { *out = en_int(0); return 1; }
            if (args[0]->k == EK_STR) { *out = en_int(en_utf8_count(args[0]->s)); return 1; }
            if (args[0]->k == EK_ARR || args[0]->k == EK_MAP) { *out = en_int(args[0]->n); return 1; }
            en_fail(c, 3, line, "「%s」は文字か並びを求めます", w ? w : "?");
            return 0;
        }
        case BI_CAT: {
            if (n >= 2 && args[0]->k == EK_ARR && args[1]->k == EK_ARR) {
                EnNode *r = en_clone(args[0]);
                for (int i = 1; i < n; i++)
                    for (int k = 0; k < args[i]->n; k++) en_push(r, en_clone(args[i]->it[k]));
                *out = r;
                return 1;
            }
            GX g;
            gx_init(&g);
            for (int i = 0; i < n; i++) {
                char *x = en_text(args[i]);
                gx_puts(&g, x);
                free(x);
            }
            *out = en_str(gx_str(&g));
            gx_free(&g);
            return 1;
        }
        case BI_ARR: {
            EnNode *r = en_arr();
            for (int i = 0; i < n; i++) en_push(r, en_clone(args[i]));
            *out = r;
            return 1;
        }
        case BI_MAP: {
            if (n % 2 != 0) { en_fail(c, 2, line, "連想は 鍵と値 の組で作ります（%d 個）", n); return 0; }
            EnNode *r = en_map();
            for (int i = 0; i + 1 < n; i += 2) {
                char *k = en_text(args[i]);
                en_setkey(r, k, en_clone(args[i + 1]));
                free(k);
            }
            *out = r;
            return 1;
        }
        case BI_BRACK: {
            if ((mark == MK_FROM || mark == MK_WO) && n >= 2) return en_index_get(c, args[0], args[1], line, out);
            EnNode *r = en_arr();
            for (int i = 0; i < n; i++) en_push(r, en_clone(args[i]));
            *out = r;
            return 1;
        }
        case BI_GET: return en_index_get(c, args[0], args[1], line, out);
        case BI_FETCH: {
            if (n == 1) {
                char *k = en_text(args[0]);
                int ok = en_store_load(c, k, line, out);
                free(k);
                return ok;
            }
            return en_index_get(c, args[0], args[1], line, out);
        }
        case BI_SETP: case BI_REPLACE:
            return en_index_set(c, args[0], args[1], args[2], line, out);
        case BI_APPEND: {
            if (!args[0] || args[0]->k != EK_ARR) {
                en_fail(c, 3, line, "「%s」は並びを求めます", w ? w : "?");
                return 0;
            }
            EnNode *r = en_clone(args[0]);
            en_push(r, en_clone(args[1]));
            *out = r;
            return 1;
        }
        case BI_MERGE: {
            if (args[0] && args[1] && args[0]->k == EK_MAP && args[1]->k == EK_MAP) {
                EnNode *r = en_clone(args[0]);
                for (int i = 0; i < args[1]->n; i++)
                    en_setkey(r, args[1]->key[i] ? args[1]->key[i] : "", en_clone(args[1]->it[i]));
                *out = r;
                return 1;
            }
            if (args[0] && args[1] && args[0]->k == EK_ARR && args[1]->k == EK_ARR) {
                EnNode *r = en_clone(args[0]);
                for (int i = 0; i < args[1]->n; i++) en_push(r, en_clone(args[1]->it[i]));
                *out = r;
                return 1;
            }
            en_fail(c, 3, line, "「%s」は同じ種類（並び同士／連想同士）を求めます", w ? w : "?");
            return 0;
        }
        case BI_LOAD: {
            char *k = en_text(args[0]);
            int ok = en_store_load(c, k, line, out);
            free(k);
            return ok;
        }
        case BI_SAVE: {
            char *k = en_text(args[1]);
            int ok = en_store_save(c, k, args[0], line, out);
            free(k);
            return ok;
        }
        case BI_NOW: *out = en_num((long long)llround(gm_now() * (double)EN_S)); return 1;
        case BI_SHOW: {
            GX g;
            gx_init(&g);
            for (int i = 0; i < n; i++) {
                if (i) gx_putc(&g, ' ');
                en_write(&g, args[i]);
            }
            printf("%s\n", gx_str(&g));
            gx_free(&g);
            *out = n > 0 ? en_clone(args[0]) : en_nil();
            return 1;
        }
        case BI_RANGE: {
            long long a = 0, b = 0;
            if (!en_need_num(c, args[0], line, w, &a)) return 0;
            if (!en_need_num(c, args[1], line, w, &b)) return 0;
            a /= EN_S;
            b /= EN_S;
            if (b - a > EN_MAXIT) { en_fail(c, 21, line, "範囲が広すぎます"); return 0; }
            EnNode *r = en_arr();
            for (long long k = a; k <= b; k++) en_push(r, en_int(k));
            *out = r;
            return 1;
        }
        case BI_FILTER: {
            if (!args[0] || args[0]->k != EK_ARR) { en_fail(c, 3, line, "「%s」は並びを求めます", w ? w : "?"); return 0; }
            if (!args[1] || args[1]->k != EK_FN) { en_fail(c, 40, line, "「%s」は手続きを求めます", w ? w : "?"); return 0; }
            EnNode *r = en_arr();
            for (int i = 0; i < args[0]->n; i++) {
                EnNode *one[1];
                one[0] = args[0]->it[i];
                EnNode *v = NULL;
                if (!en_call_fn(c, args[1], one, 1, line, &v)) { en_release(r); return 0; }
                int t = en_truthy(v);
                en_release(v);
                if (t) en_push(r, en_clone(args[0]->it[i]));
            }
            *out = r;
            return 1;
        }
        case BI_MAPF: {
            if (!args[0] || args[0]->k != EK_ARR) { en_fail(c, 3, line, "「%s」は並びを求めます", w ? w : "?"); return 0; }
            if (!args[1] || args[1]->k != EK_FN) { en_fail(c, 40, line, "「%s」は手続きを求めます", w ? w : "?"); return 0; }
            EnNode *r = en_arr();
            for (int i = 0; i < args[0]->n; i++) {
                EnNode *one[1];
                one[0] = args[0]->it[i];
                EnNode *v = NULL;
                if (!en_call_fn(c, args[1], one, 1, line, &v)) { en_release(r); return 0; }
                en_push(r, v);
            }
            *out = r;
            return 1;
        }
        case BI_SORT: {
            if (!args[0] || args[0]->k != EK_ARR) { en_fail(c, 3, line, "「%s」は並びを求めます", w ? w : "?"); return 0; }
            EnNode *r = en_clone(args[0]);
            if (r->n > 1) qsort(r->it, (size_t)r->n, sizeof(EnNode *), en_sort_cmp);
            *out = r;
            return 1;
        }
        case BI_LABEL: {
            if (args[0] && args[0]->label) *out = en_str(args[0]->label);
            else *out = en_str("無縁");
            return 1;
        }
        case BI_NOT: *out = en_bool(!en_truthy(args[0])); return 1;
        case BI_AND: *out = en_bool(en_truthy(args[0]) && en_truthy(args[1])); return 1;
        case BI_OR: *out = en_bool(en_truthy(args[0]) || en_truthy(args[1])); return 1;
        case BI_INVOKE: {
            char *rel = en_text(args[0]);
            char *fn = en_text(args[1]);
            EnNode *req = (n >= 3) ? args[2] : NULL;
            int ok = en_module_invoke(c, rel, fn, req, line, out);
            free(rel);
            free(fn);
            return ok;
        }
    }
    en_fail(c, 40, line, "「%s」という組込は知りません", w ? w : "?");
    return 0;
}

/* =============================== 外部との接点（ev_load / ev_eval など） =============================== */

struct EvProg {
    EnAst *prog;
    EnEnv *env;
    char *path;
    EnPool pool;
};

/* 別の縁文（モジュール）の手続きを まねく。
 *   道筋 と 名前 と 要求 を ひきこむ
 * 一度ひらいた縁文は そのまま覚えておく（毎回読み直すと遅いため）。
 * 状態は持たない。記憶は 蔵 だけが持つ。 */
#define EN_MODCACHE 48
static struct { char *path; EvProg *prog; } g_en_modcache[EN_MODCACHE];
static int g_en_modcount = 0;

static EvProg *en_module_of(const char *root, const char *rel, char *err, size_t errlen) {
    char path[1600];
    char first[700];
    gm_zero(first, sizeof first);
    /* 探す順: ルート直下 → 親 → 環境変数 ENISHI_MODULE_DIRS（; 区切り）。
     * アプリ固有のディレクトリ名は言語側に書かない。 */
    const char *extra = getenv("ENISHI_MODULE_DIRS");
    char extras[1024];
    extras[0] = 0;
    if (extra && *extra) snprintf(extras, sizeof extras, "%s", extra);
    int cands = 0;
    for (cands = 0; cands < 2 + 8; cands++) {
        if (cands == 0) snprintf(path, sizeof path, "%s/%s", root, rel);
        else if (cands == 1) snprintf(path, sizeof path, "%s/../%s", root, rel);
        else {
            /* 追加ディレクトリ（; 区切り）を順に試す */
            static char *save = NULL;
            static char buf[1024];
            if (cands == 2) { snprintf(buf, sizeof buf, "%s", extras); save = buf; }
            char *semi = save ? strchr(save, ';') : NULL;
            if (!save || !*save) break;
            if (semi) *semi = 0;
            snprintf(path, sizeof path, "%s/%s/%s", root, save, rel);
            save = semi ? semi + 1 : NULL;
        }
        for (int i = 0; i < g_en_modcount; i++) {
            if (strcmp(g_en_modcache[i].path, path) == 0) return g_en_modcache[i].prog;
        }
        gm_zero(err, errlen);
        EvProg *p = ev_load(path, err, errlen);
        if (p) {
            if (g_en_modcount < EN_MODCACHE) {
                g_en_modcache[g_en_modcount].path = gm_dup(path);
                g_en_modcache[g_en_modcount].prog = p;
                g_en_modcount++;
            }
            return p;
        }
        /* 最初の候補（＝綴り通り）の失敗理由を残す */
        if (!first[0] && err[0]) snprintf(first, sizeof first, "%s", err);
    }
    if (first[0]) snprintf(err, errlen, "%s", first);
    return NULL;
}

static int en_module_invoke(EnCtx *c, const char *rel, const char *fn, EnNode *req, int line, EnNode **out) {
    if (!rel || !*rel) { en_fail(c, 30, line, "ひきこむ縁文の道筋が空です"); return 0; }
    if (!fn || !*fn) { en_fail(c, 1, line, "ひきこむ手続きの名前が空です"); return 0; }
    if (c->depth >= 200) { en_fail(c, 22, line, "縁文の ひきこみが深すぎます（縁が絡まりました）"); return 0; }
    const char *root = gm_host_root ? gm_host_root : ".";
    char err[700];
    gm_zero(err, sizeof err);
    EvProg *p = en_module_of(root, rel, err, sizeof err);
    if (!p) { en_fail(c, 30, line, "縁文「%s」を ひらけません（%s）", rel, err[0] ? err : "?"); return 0; }
    EnNode *fv = en_env_get(p->env, fn);
    if (!fv) { en_fail(c, 1, line, "縁文「%s」に「%s」という手続きは結ばれていません", rel, fn); return 0; }
    /* 要求 が 並び なら、その中身を引数として並べる（複数引数の手続きを呼べる） */
    EnNode *args[EN_MAXARGS];
    int nargs = 0;
    if (req && req->k == EK_ARR) {
        nargs = req->n;
        if (nargs > EN_MAXARGS) nargs = EN_MAXARGS;
        for (int i = 0; i < nargs; i++) args[i] = req->it[i];
    } else {
        args[0] = req ? req : NULL;
        nargs = 1;
    }
    c->depth++;
    int ok = en_call_fn(c, fv, args, nargs, line, out);
    c->depth--;
    if (!ok && !c->err[0]) en_fail(c, 30, line, "縁文「%s」の「%s」が こたえません", rel, fn);
    return ok;
}


static char *en_read_source(const char *path) {
    char *src = gm_read_file(path, NULL);
    if (src) return src;
    char p[2400];
#ifdef _WIN32
    char exe[2048];
    DWORD n = GetModuleFileNameA(NULL, exe, (DWORD)sizeof exe);
    if (n > 0 && n < sizeof exe) {
        exe[n] = 0;
        char *slash = strrchr(exe, '\\');
        if (slash) {
            *slash = 0;
            snprintf(p, sizeof p, "%s/%s", exe, path);
            src = gm_read_file(p, NULL);
            if (src) return src;
            snprintf(p, sizeof p, "%s/../%s", exe, path);
            src = gm_read_file(p, NULL);
            if (src) return src;
            const char *base = strrchr(path, '/');
            if (!base) base = strrchr(path, '\\');
            if (base) {
                snprintf(p, sizeof p, "%s/%s", exe, base + 1);
                src = gm_read_file(p, NULL);
                if (src) return src;
            }
        }
    }
#endif
    (void)p;
    return NULL;
}

EvProg *ev_load(const char *path, char *err, size_t errlen) {
    gm_zero(err, errlen);
    char *src = en_read_source(path);
    if (!src) {
        gm_err(err, errlen, "縁切れ E-縁20: 縁文が読めません: %s", path);
        return NULL;
    }
    EnAst *prog = en_parse_program(src, err, errlen);
    free(src);
    if (!prog) return NULL;
    EvProg *ev = (EvProg *)calloc(1, sizeof(EvProg));
    if (!ev) exit(9);
    ev->prog = prog;
    ev->env = en_env_new(NULL);
    ev->path = gm_dup(path);
    EnCtx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.global = ev->env;
    EnNode *v = NULL;
    int ok = en_run_block(&ctx, ev->env, prog, &v);
    en_release(v);
    if (ctx.store_open) gm_store_close(&ctx.store);
    ev->pool = ctx.pool;          /* 手続きの殻は EvProg が持ち続ける */
    if (!ok) {
        gm_err(err, errlen, "%s", ctx.err[0] ? ctx.err : "縁切れ E-縁20: 読み込みに失敗しました");
        ev_release(ev);
        return NULL;
    }
    return ev;
}

void ev_release(EvProg *p) {
    if (!p) return;
    en_pool_free(&p->pool);
    en_ast_free(p->prog);
    en_env_free(p->env);
    free(p->path);
    free(p);
}

GJ *ev_invoke(EvProg *p, const char *fn, const GJ *req, char *err, size_t errlen) {
    gm_zero(err, errlen);
    if (!p) {
        gm_err(err, errlen, "縁切れ E-縁20: 縁文が読み込まれていません");
        return NULL;
    }
    EnNode *fv = en_env_get(p->env, fn);
    if (!fv) {
        gm_err(err, errlen, "縁切れ E-縁01: 「%s」という手続きは結ばれていません", fn);
        return NULL;
    }
    EnCtx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.global = p->env;
    EnNode *argn = en_from_gj(req ? req : NULL);
    EnNode *args[1];
    args[0] = argn;
    EnNode *res = NULL;
    int ok = en_call_fn(&ctx, fv, args, 1, 1, &res);
    if (ctx.store_open) gm_store_close(&ctx.store);
    en_release(argn);
    if (!ok) {
        gm_err(err, errlen, "%s", ctx.err[0] ? ctx.err : "縁切れ E-縁20: 実行に失敗しました");
        en_release(res);
        return NULL;
    }
    GJ *j = en_to_gj(res);
    en_release(res);
    return j;
}

GJ *ev_eval(const char *source, const char *fn, const GJ *req, char *err, size_t errlen) {
    gm_zero(err, errlen);
    EnAst *prog = en_parse_program(source ? source : "", err, errlen);
    if (!prog) return NULL;
    EnEnv *env = en_env_new(NULL);
    EnCtx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.global = env;
    EnNode *v = NULL;
    int ok = en_run_block(&ctx, env, prog, &v);
    GJ *res = NULL;
    if (ok) {
        const char *target = (fn && *fn) ? fn : NULL;
        if (target) {
            EnNode *fv = en_env_get(env, target);
            if (!fv) {
                gm_err(err, errlen, "縁切れ E-縁01: 「%s」という手続きは結ばれていません", target);
                ok = 0;
            } else {
                en_release(v);
                v = NULL;
                EnNode *argn = en_from_gj(req ? req : NULL);
                EnNode *args[1];
                args[0] = argn;
                EnNode *r2 = NULL;
                ok = en_call_fn(&ctx, fv, args, 1, 1, &r2);
                en_release(argn);
                v = r2;
            }
        }
        if (ok) {
            res = en_to_gj(v);
        } else if (!err[0]) {
            gm_err(err, errlen, "%s", ctx.err[0] ? ctx.err : "縁切れ E-縁20: 実行に失敗しました");
        }
    } else {
        gm_err(err, errlen, "%s", ctx.err[0] ? ctx.err : "縁切れ E-縁20: 実行に失敗しました");
    }
    en_release(v);
    if (ctx.store_open) gm_store_close(&ctx.store);
    en_env_free(env);
    en_ast_free(prog);
    return res;
}

/* ---- 構文木の JSON ---- */

static const char *en_ak_name(AK k) {
    switch (k) {
        case A_NUM: return "num";
        case A_STR: return "str";
        case A_BOOL: return "bool";
        case A_NIL: return "nil";
        case A_IDENT: return "ident";
        case A_ARR: return "array";
        case A_MAP: return "map";
        case A_BUILTIN: return "builtin";
        case A_CALL: return "call";
        case A_BIND: return "bind";
        case A_SAVE: return "save";
        case A_IF: return "if";
        case A_LOOP: return "loop";
        case A_DEF: return "def";
        case A_RET: return "ret";
        case A_BLOCK: return "block";
    }
    return "?";
}

static GJ *en_ast_json(EnAst *a) {
    if (!a) return gj_null();
    GJ *o = gj_obj();
    gj_set(o, "k", gj_str(en_ak_name(a->k)));
    gj_set(o, "line", gj_num(a->line));
    switch (a->k) {
        case A_NUM: gj_set(o, "v", gj_num((double)a->fx / (double)EN_S)); break;
        case A_STR: gj_set(o, "v", gj_str(a->s ? a->s : "")); break;
        case A_BOOL: gj_set(o, "v", gj_bool(a->b)); break;
        case A_IDENT: gj_set(o, "name", gj_str(a->s ? a->s : "")); break;
        case A_BIND: gj_set(o, "name", gj_str(a->s ? a->s : "")); gj_set(o, "kizuna", gj_bool(a->b)); break;
        case A_DEF: {
            gj_set(o, "name", gj_str(a->s ? a->s : ""));
            GJ *ps = gj_arr();
            for (int i = 0; i < a->nkey; i++) gj_push(ps, gj_str(a->key[i]));
            gj_set(o, "params", ps);
            break;
        }
        case A_LOOP: gj_set(o, "kind", gj_str(a->s ? a->s : "")); break;
        case A_BUILTIN:
            gj_set(o, "verb", gj_str(a->s ? a->s : ""));
            gj_set(o, "id", gj_num(a->bi));
            gj_set(o, "mark", gj_num(a->mark));
            break;
        default: break;
    }
    if (a->k == A_MAP) {
        GJ *ks = gj_arr();
        for (int i = 0; i < a->nkey; i++) gj_push(ks, gj_str(a->key[i]));
        gj_set(o, "keys", ks);
    }
    if (a->n > 0) {
        GJ *kids = gj_arr();
        gj_set(o, "it", kids);
        for (int i = 0; i < a->n; i++) gj_push(kids, en_ast_json(a->it[i]));
    }
    return o;
}

GJ *ev_ast(const char *source, char *err, size_t errlen) {
    gm_zero(err, errlen);
    EnAst *prog = en_parse_program(source ? source : "", err, errlen);
    if (!prog) return NULL;
    GJ *o = gj_obj();
    gj_set(o, "lang", gj_str("enishi"));
    gj_set(o, "native", gj_str("縁"));
    gj_set(o, "grammar", gj_str("sov-sentence"));
    GJ *stmts = gj_arr();
    gj_set(o, "stmts", stmts);
    for (int i = 0; i < prog->n; i++) gj_push(stmts, en_ast_json(prog->it[i]));
    en_ast_free(prog);
    return o;
}

/* =============================== 言語情報 =============================== */

const char *gm_meta(void) {
    return "{"
           "\"lang\":\"enishi\","
           "\"native\":\"縁\","
           "\"roman\":\"ENISHI\","
           "\"ext\":\"eni\","
           "\"source_name\":\"縁文\","
           "\"tagline\":\"縁が縁を呼ぶ\","
           "\"concept\":\"縁の連なり（SOV 文）\","
           "\"grammar\":\"sov-sentence\","
           "\"value_model\":\"縁ノード（値＋関係）\","
           "\"errors\":\"縁切れ（E-縁nn）\","
           "\"host_api\":\"点分け かこ.ひらく\","
           "\"block_style\":\"「〜を終える」句で閉じる\","
           "\"call_style\":\"後置（動詞が文末）\","
           "\"index_base\":\"1\","
           "\"number_model\":\"十進固定小数点（6 桁）\","
           "\"storage_key\":\"enishi_forum\","
           "\"glyph_family\":\"ひらがな＋「」\""
           "}";
}

GJ *gm_tokens(void) {
    static const struct { const char *name; const char *g[3]; const char *role; const char *note; } T[] = {
        { "束縛", { "たのむ", "むすぶ", "つなぐ" }, "値を名に結ぶ", "文末の動詞" },
        { "表示", { "しるす", "のこす", "かきとめる" }, "値を書き残す", "文末の動詞" },
        { "条件", { "かりに", "まし", "もしも" }, "句を開く", "文頭の語" },
        { "でなければ", { "ちがえば", "さもなくば", "なければ" }, "句を分ける", "文頭の語" },
        { "繰り返し", { "くりかえす", "かさねる", "めぐる" }, "句を巡らす", "文末の動詞" },
        { "戻す", { "もどす", "わたす", "かえしあたえる" }, "値を返す", "文末の動詞" },
        { "関数定義", { "つくる", "しつらえる", "こしらえる" }, "手続きを拵える", "文頭と文末" },
        { "呼び出し", { "よぶ", "よびだす", "こえかける" }, "手続きを呼ぶ", "文末の動詞" },
        { "読み出し", { "ひろう", "とりだす", "よみだす" }, "中身を取り出す", "文末の動詞" },
        { "書き込み", { "いれる", "おく", "うめこむ" }, "中身に入れる", "文末の動詞" },
        { "保存", { "おさめる", "たくわえる", "しまいこむ" }, "蔵に収める", "文末の動詞" },
        { "読込", { "あける", "とりよせる", "ひらきたす" }, "蔵から開く", "文末の動詞" },
        { "真", { "まこと", "ほんとう", "○" }, "真なる値", "値の位置" },
        { "偽", { "いつわり", "うそ", "×" }, "偽なる値", "値の位置" },
        { "かつ", { "とともに", "および", "∧" }, "二つとも", "式の間" },
        { "または", { "あるいは", "もしくは", "∨" }, "どちらか", "式の間" },
        { "否定", { "ことならず", "にあらず", "¬" }, "打ち消す", "式の前" },
        { "数える", { "かぞえる", "はかる", "かず" }, "数を数える", "文末の動詞" },
        { "ブロック終わり", { "おわる", "むすぶ", "しまい" }, "句を閉じる", "単独の行" },
    };
    GJ *a = gj_arr();
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        GJ *o = gj_obj();
        gj_set(o, "name", gj_str(T[i].name));
        GJ *g = gj_arr();
        for (int k = 0; k < 3; k++) gj_push(g, gj_str(T[i].g[k]));
        gj_set(o, "glyphs", g);
        gj_set(o, "role", gj_str(T[i].role));
        gj_set(o, "note", gj_str(T[i].note));
        gj_push(a, o);
    }
    return a;
}

GJ *gm_builtins(void) {
    static const struct { const char *name; const char *g[3]; const char *note; } B[] = {
        { "足す", { "たす", "くわえる", "＋" }, "算術・後置は「A と B を たす」" },
        { "引く", { "ひく", "のぞく", "−" }, "算術" },
        { "掛ける", { "かける", "しげく", "×" }, "算術" },
        { "割る", { "わる", "わける", "÷" }, "算術（ゼロ割は 縁切れ E-縁07）" },
        { "余り", { "あまり", "のこり", "％" }, "算術" },
        { "等しい", { "ひとしい", "おなじ", "＝" }, "比較" },
        { "小さい", { "ちいさい", "ひくい", "＜" }, "比較" },
        { "大きい", { "おおきい", "たかい", "＞" }, "比較" },
        { "文字列化", { "もじに", "かきあらわす", "〝" }, "固定小数点を文字に" },
        { "数化", { "かずに", "よみとる", "〟" }, "文字を数に" },
        { "長さ", { "ながさ", "かぞえ", "｜" }, "文字数・要素数" },
        { "連結", { "つらねる", "つなげる", "＋＋" }, "文字と文字・並びと並び" },
        { "配列", { "ならべる", "れつ", "［］" }, "並びを作る" },
        { "連想", { "しるし", "くみ", "｛｝" }, "鍵と値の組から連想を作る" },
        { "取り出し", { "よみだす", "ひきだす", "ひろう" }, "添字は 1 起算" },
        { "入れる", { "いれこむ", "おきいれる", "←" }, "複製して入れた新しい値" },
        { "追加", { "つけたす", "そえる", "≫" }, "末尾に足した新しい並び" },
        { "差し替え", { "おきかえる", "いれかえる", "⇔" }, "複製して差し替えた新しい値" },
        { "合流", { "あわせる", "まとめる", "∪" }, "並び同士・連想同士" },
        { "読込", { "ひらきだす", "ひらきたす", "↥" }, "蔵から並びを開く" },
        { "保存", { "おさめこむ", "たくわえる", "↧" }, "並びを蔵に収める" },
        { "今", { "げんざい", "とき", "⌚" }, "秒の数" },
        { "表示", { "かきだす", "しるしだす", "»" }, "値を書き出す" },
        { "範囲", { "あいだ", "はんい", "…" }, "a から b までの並び" },
        { "絞り込み", { "えらぶ", "こす", "⌕" }, "手続きが真の要素だけ" },
        { "写す", { "うつす", "はねかえる", "↦" }, "手続きで写した並び" },
        { "並べ替え", { "ならべかえる", "そろえる", "⇅" }, "数の順・文字の順" },
        { "縁", { "えにし", "むすびめ", "⋈" }, "縁ノードの関係ラベル" },
    };
    GJ *a = gj_arr();
    for (size_t i = 0; i < sizeof B / sizeof B[0]; i++) {
        GJ *o = gj_obj();
        gj_set(o, "name", gj_str(B[i].name));
        GJ *g = gj_arr();
        for (int k = 0; k < 3; k++) gj_push(g, gj_str(B[i].g[k]));
        gj_set(o, "glyphs", g);
        gj_set(o, "form", gj_str("後置"));
        gj_set(o, "note", gj_str(B[i].note));
        gj_push(a, o);
    }
    return a;
}

/* =============================== プログラム表 ===============================
 *
 * ここは言語の側。**特定のアプリの中身は一切知らない。**
 *
 * ルート（URL の <route>）と、その実体である縁文（.eni）の対応は、
 * アプリ側が置いた設定ファイルから読む。探す順番:
 *
 *   1. 環境変数 ENISHI_PROGRAMS   … "route=道筋;route=道筋" の形
 *   2. <ルート>/enishi.programs    … 1 行 1 件 "route = 道筋"
 *   3. <ルート>/programs/          … ディレクトリを走査し、拡張子 .eni を全部拾う
 *
 * どれも無ければ空の表を返す（言語としては「まだ何も無い」が正しい答え）。
 * つまり、この解釈器はどのアプリにも属さず、アプリの方が解釈器に道筋を教える。
 */
#define EN_MAXPROG 64
static struct { char *route; char *file; char *api; char *page; } g_en_prog[EN_MAXPROG];
static int g_en_progn = 0;
static int g_en_prog_loaded = 0;

static void en_prog_add(const char *route, const char *file,
                        const char *api, const char *page) {
    if (g_en_progn >= EN_MAXPROG) return;
    if (!route || !*route || !file || !*file) return;
    /* 同じルートは先着優先 */
    for (int i = 0; i < g_en_progn; i++)
        if (strcmp(g_en_prog[i].route, route) == 0) return;
    g_en_prog[g_en_progn].route = gm_dup(route);
    g_en_prog[g_en_progn].file = gm_dup(file);
    g_en_prog[g_en_progn].api = gm_dup(api && *api ? api : "api");
    g_en_prog[g_en_progn].page = gm_dup(page && *page ? page : "page");
    g_en_progn++;
}

/* 全角 ＃（U+FF03）は UTF-8 で EF BC 83。C の文字リテラルには入らないので
 * バイト列で判定する。 */
static int en_is_hash(const char *p) {
    if (*p == '#') return 1;
    return (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBC
           && (unsigned char)p[2] == 0x83;
}

/* "route = 道筋" あるいは "route=道筋" を 1 行ぶん読む */
static void en_prog_line(const char *line) {
    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p || en_is_hash(p)) return;
    char route[256], file[1024];
    int ri = 0, fi = 0;
    while (*p && *p != '=' && *p != ' ' && *p != '\t' && ri < (int)sizeof route - 1)
        route[ri++] = *p++;
    route[ri] = 0;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '=') return;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    while (*p && *p != '\r' && *p != '\n' && !en_is_hash(p)
           && fi < (int)sizeof file - 1)
        file[fi++] = *p++;
    while (fi > 0 && (file[fi - 1] == ' ' || file[fi - 1] == '\t')) fi--;
    file[fi] = 0;
    if (ri > 0 && fi > 0) en_prog_add(route, file, "api", "page");
}

/* ディレクトリを走査して *.eni を拾う（言語は中身を解釈しない。名前だけ使う） */
static void en_prog_scan_dir(const char *dir, const char *prefix) {
    char pat[2100];
    snprintf(pat, sizeof pat, "%s/*", dir);
#ifdef _WIN32
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const char *nm = fd.cFileName;
        size_t n = strlen(nm);
        if (n < 5 || strcmp(nm + n - 4, ".eni") != 0) continue;
        char route[256];
        size_t r = n - 4;
        if (r >= sizeof route) r = sizeof route - 1;
        memcpy(route, nm, r);
        route[r] = 0;
        char file[1024];
        if (prefix && *prefix) snprintf(file, sizeof file, "%s/%s", prefix, nm);
        else snprintf(file, sizeof file, "%s", nm);
        en_prog_add(route, file, "api", "page");
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *nm = de->d_name;
        size_t n = strlen(nm);
        if (n < 5 || strcmp(nm + n - 4, ".eni") != 0) continue;
        char route[256];
        size_t r = n - 4;
        if (r >= sizeof route) r = sizeof route - 1;
        memcpy(route, nm, r);
        route[r] = 0;
        char file[1024];
        if (prefix && *prefix) snprintf(file, sizeof file, "%s/%s", prefix, nm);
        else snprintf(file, sizeof file, "%s", nm);
        en_prog_add(route, file, "api", "page");
    }
    closedir(d);
#endif
}

static void en_prog_load(void) {
    if (g_en_prog_loaded) return;
    g_en_prog_loaded = 1;
    const char *root = gm_host_root ? gm_host_root : ".";

    /* 1) 環境変数 */
    const char *envp = getenv("ENISHI_PROGRAMS");
    if (envp && *envp) {
        char buf[4096];
        snprintf(buf, sizeof buf, "%s", envp);
        char *save = buf;
        char *semi = strchr(save, ';');
        while (save && *save) {
            if (semi) *semi = 0;
            en_prog_line(save);
            save = semi ? semi + 1 : NULL;
            semi = save ? strchr(save, ';') : NULL;
        }
    }

    /* 2) ルート直下の設定ファイル */
    char cfg[2100];
    snprintf(cfg, sizeof cfg, "%s/enishi.programs", root);
    FILE *fp = gm_fopen_utf8(cfg, "rb");
    if (fp) {
        char line[2048];
        while (fgets(line, sizeof line, fp)) {
            size_t L = strlen(line);
            while (L > 0 && (line[L - 1] == '\n' || line[L - 1] == '\r')) line[--L] = 0;
            en_prog_line(line);
        }
        fclose(fp);
    }

    /* 3) programs/ ディレクトリ走査 */
    char pdir[2100];
    snprintf(pdir, sizeof pdir, "%s/programs", root);
    if (gm_isdir_utf8(pdir)) en_prog_scan_dir(pdir, "programs");
}

GJ *gm_programs(void) {
    en_prog_load();
    GJ *a = gj_arr();
    for (int i = 0; i < g_en_progn; i++) {
        GJ *o = gj_obj();
        gj_set(o, "route", gj_str(g_en_prog[i].route));
        gj_set(o, "file", gj_str(g_en_prog[i].file));
        gj_set(o, "api", gj_str(g_en_prog[i].api));
        gj_set(o, "page", gj_str(g_en_prog[i].page));
        gj_push(a, o);
    }
    return a;
}
/* 旧・固定ルート表は廃止（言語はアプリを知らない）。ルートは enishi.programs から読む。 */

/* =============================== 自己試験 =============================== */

static GJ *en_self_run(const char *body, char *err, size_t errlen) {
    GX src;
    gx_init(&src);
    gx_puts(&src, "つくる main に しつらえる\n");
    gx_puts(&src, body ? body : "");
    gx_puts(&src, "\nを おわる\n");
    GJ *req = gj_obj();
    GJ *v = ev_eval(gx_str(&src), "main", req, err, errlen);
    gj_free(req);
    gx_free(&src);
    return v;
}

static int en_self_num(GX *out, const char *label, const char *body, const char *want) {
    char err[700];
    gm_zero(err, sizeof err);
    GJ *v = en_self_run(body, err, sizeof err);
    if (!v) {
        gx_printf(out, "[NG] %s: %s\n", label, err[0] ? err : "执行不了");
        return 1;
    }
    char buf[128];
    int ok = 0;
    if (v->k == GJ_NUM) {
        double d = v->num;
        if (fabs(d - atof(want)) < 1e-9) ok = 1;
        snprintf(buf, sizeof buf, "%.6g", d);
    } else {
        char *s = gj_to_string(v);
        snprintf(buf, sizeof buf, "%s", s);
        free(s);
    }
    gj_free(v);
    if (!ok) {
        gx_printf(out, "[NG] %s: %s（期待 %s）\n", label, buf, want);
        return 1;
    }
    gx_printf(out, "[OK] %s\n", label);
    return 0;
}

static int en_self_str(GX *out, const char *label, const char *body, const char *want) {
    char err[700];
    gm_zero(err, sizeof err);
    GJ *v = en_self_run(body, err, sizeof err);
    if (!v) {
        gx_printf(out, "[NG] %s: %s\n", label, err[0] ? err : "执行不了");
        return 1;
    }
    int ok = (v->k == GJ_STR && v->s && strcmp(v->s, want) == 0);
    char *got = gj_to_string(v);
    gj_free(v);
    if (!ok) {
        gx_printf(out, "[NG] %s: %s（期待「%s」）\n", label, got, want);
        free(got);
        return 1;
    }
    free(got);
    gx_printf(out, "[OK] %s\n", label);
    return 0;
}

static int en_self_bool(GX *out, const char *label, const char *body, int want) {
    char err[700];
    gm_zero(err, sizeof err);
    GJ *v = en_self_run(body, err, sizeof err);
    if (!v) {
        gx_printf(out, "[NG] %s: %s\n", label, err[0] ? err : "执行不了");
        return 1;
    }
    int ok = (v->k == GJ_BOOL && (v->b != 0) == (want != 0));
    gj_free(v);
    if (!ok) {
        gx_printf(out, "[NG] %s: 真假值不一致\n", label);
        return 1;
    }
    gx_printf(out, "[OK] %s\n", label);
    return 0;
}

static int en_self_err(GX *out, const char *label, const char *body, const char *code) {
    char err[700];
    gm_zero(err, sizeof err);
    GJ *v = en_self_run(body, err, sizeof err);
    int ok = (v == NULL && strstr(err, code) != NULL && strstr(err, "縁切れ") != NULL);
    if (v) gj_free(v);
    if (!ok) {
        gx_printf(out, "[NG] %s: %s\n", label, err[0] ? err : "本应报错却没有报错");
        return 1;
    }
    gx_printf(out, "[OK] %s（%s）\n", label, code);
    return 0;
}

int gm_selftest(GX *out) {
    int fails = 0;
    fails += en_self_num(out, "算術・たす", "  5 と 3 を たす を もどす", "8");
    fails += en_self_num(out, "別名・くわえる", "  5 と 3 を くわえる を もどす", "8");
    fails += en_self_num(out, "記号・＋", "  5 と 3 を ＋ を もどす", "8");
    fails += en_self_num(out, "中置き・5 ＋ 3", "  5 ＋ 3 を もどす", "8");
    fails += en_self_num(out, "引き算", "  10 と 4 を ひく を もどす", "6");
    fails += en_self_num(out, "掛け算・小数", "  2.5 と 4 を かける を もどす", "10");
    fails += en_self_num(out, "割り算・7÷2", "  7 と 2 を わる を もどす", "3.5");
    fails += en_self_str(out, "固定小数点の表示 1÷3", "  1 と 3 を わる を もじに を もどす", "0.333333");
    fails += en_self_num(out, "余り", "  7 と 3 を あまり を もどす", "1");
    fails += en_self_bool(out, "比較・小さい", "  3 と 5 を ちいさい を もどす", 1);
    fails += en_self_bool(out, "比較・等しい", "  8 と 8 を ひとしい を もどす", 1);
    fails += en_self_bool(out, "偽リテラル ×", "  × を もどす", 0);
    fails += en_self_bool(out, "真リテラル ○", "  ○ を もどす", 1);
    fails += en_self_str(out, "縁ラベル・むすぶ", "  5 を いつつ に むすぶ\n  えにし いつつ を もどす", "いつつ");
    fails += en_self_str(out, "文字列の連結", "  「あ」 と 「い」 を つらねる を もどす", "あい");
    fails += en_self_num(out, "文字列の長さ（文字数）", "  「あいう」 を かぞえる を もどす", "3");
    fails += en_self_str(out, "並びの 1 起算", "  ［ 「あ」 ， 「い」 ］ から 2 を よみだす を もどす", "い");
    fails += en_self_num(out, "連想の取り出し", "  ｛ 「x」 ： 7 ｝ から 「x」 を よみだす を もどす", "7");
    fails += en_self_num(out, "束縛と再束縛", "  1 を あ に たのむ\n  あ と 1 を たす を あ に たのむ\n  あ を もどす", "2");
    fails += en_self_num(out, "関数定義と後置呼び出し",
                         "つくる たすよ に あ と い を しつらえる\n  あ と い を たす を もどす\nを おわる\n"
                         "  3 と 4 を たすよ に よぶ を もどす", "7");
    fails += en_self_num(out, "再帰（5 の階乗）",
                         "つくる かいじょう に ん を しつらえる\n"
                         "  かりに ん が 1 と ちいさければ\n    1 を もどす\n  を おわる\n"
                         "  ん と （ ん から 1 を ひく を かいじょう に よぶ ） を かける を もどす\n"
                         "を おわる\n"
                         "  5 を かいじょう に よぶ を もどす", "120");
    fails += en_self_str(out, "かりに／ちがえば",
                         "  3 を あ に たのむ\n"
                         "  かりに あ が 5 と おおきければ\n    「おおきい」 を もどす\n  ちがえば\n    「ちいさい」 を もどす\n  を おわる", "ちいさい");
    fails += en_self_num(out, "繰り返し（1〜5 の和）",
                         "  0 を ごうけい に たのむ\n"
                         "  1 から 5 まで くりかえす\n"
                         "    ごうけい と かい を たす を ごうけい に たのむ\n"
                         "  を おわる\n"
                         "  ごうけい を もどす", "15");
    fails += en_self_num(out, "回数繰り返し",
                         "  0 を ごうけい に たのむ\n"
                         "  4 かい かさねる\n    ごうけい と かい を たす を ごうけい に たのむ\n  を おわる\n"
                         "  ごうけい を もどす", "10");
    fails += en_self_err(out, "未定義の名前", "  みしらぬ を もどす", "E-縁01");
    fails += en_self_err(out, "ゼロで割った", "  1 と 0 を わる を もどす", "E-縁07");
    fails += en_self_err(out, "添字が範囲外", "  ［ 1 ， 2 ］ から 9 を よみだす を もどす", "E-縁11");
    fails += en_self_err(out, "呼べない値", "  5 を あ に たのむ\n  あ を よぶ を もどす", "E-縁40");
    fails += en_self_err(out, "型が違う", "  1 と 「あ」 を たす を もどす", "E-縁03");
    fails += en_self_err(out, "引数の数が合わない", "  1 を たす を もどす", "E-縁02");
    fails += en_self_num(out, "数化（文字→数）", "  「12.5」 を かずに を もどす", "12.5");
    fails += en_self_str(out, "数→文字（42）", "  42 を もじに を もどす", "42");
    fails += en_self_str(out, "数→文字（3.5）", "  3.5 を もじに を もどす", "3.5");
    /* 保存と読込（往復） */
    {
        char err[700];
        gm_zero(err, sizeof err);
        GJ *v = en_self_run(
            "  ［ 1 ， 2 ， 3 ］ を 「enishi_selftest」 に おさめる\n"
            "  「enishi_selftest」 を あける を もどす", err, sizeof err);
        int ok = (v && v->k == GJ_ARR && v->n == 3);
        if (!ok) {
            gx_printf(out, "[NG] 保存与读取往返: %s\n", err[0] ? err : "值不一致");
            fails++;
        } else {
            gx_printf(out, "[OK] 保存与读取往返\n");
        }
        if (v) gj_free(v);
    }
    /* 巡る繰り返し */
    {
        char err[700];
        gm_zero(err, sizeof err);
        GJ *v = en_self_run(
            "  0 を ごうけい に たのむ\n"
            "  ［ 1 ， 2 ， 3 ］ を めぐる\n"
            "    ごうけい と かい を たす を ごうけい に たのむ\n"
            "  を おわる\n"
            "  ごうけい を もどす", err, sizeof err);
        int ok = (v && v->k == GJ_NUM && fabs(v->num - 6.0) < 1e-9);
        if (!ok) {
            gx_printf(out, "[NG] 遍历并び的循环\n");
            fails++;
        } else {
            gx_printf(out, "[OK] 遍历并び的循环\n");
        }
        if (v) gj_free(v);
    }
    /* 別名が同じ値になること（zoo の核） */
    {
        const char *forms[4] = { "  5 と 3 を たす を もどす",
                                 "  5 と 3 を くわえる を もどす",
                                 "  5 と 3 を ＋ を もどす",
                                 "  5 ＋ 3 を もどす" };
        int same = 1;
        double base = 0;
        for (int i = 0; i < 4; i++) {
            char err[700];
            gm_zero(err, sizeof err);
            GJ *v = en_self_run(forms[i], err, sizeof err);
            if (!v || v->k != GJ_NUM) { same = 0; if (v) gj_free(v); break; }
            if (i == 0) base = v->num;
            else if (fabs(v->num - base) > 1e-9) same = 0;
            gj_free(v);
        }
        if (!same) {
            gx_printf(out, "[NG] 不同写法同一结果（たす 四种）\n");
            fails++;
        } else {
            gx_printf(out, "[OK] 不同写法同一结果（たす 四种）\n");
        }
    }
    return fails;
}

/* =============================== 対話（REPL）の本体 ===============================
 *
 * 一行ずつ読んで評価する。ここが要点:
 *   ・環境（変数・手続き）は **行をまたいで残る** —— 対話で x を決めたら次の行で使える。
 *   ・手続きの殻（EnFn）と構文木（AST）は捨てずに溜めておく。溜めた殻は
 *     セッションを閉じるまで生かしておく必要があるので EnPool に積む。
 *   ・1 行だけの塊（かりに … を おわる）は、その行の中で閉じていれば 1 回で評価できる。
 *     閉じていなければ「継続行」とみなして次行を待つ（呼び手が判断できるよう
 *     未完了フラグを返す）。
 *   ・エラーが出ても環境は壊さない（次の行から続けられる）。
 */

struct EvRepl {
    EnEnv *env;      /* 対話の大域環境（行をまたいで生き続ける） */
    EnPool pool;     /* 溜めた手続きの殻 */
    EnAst **asts;    /* 評価し終えた構文木（殻が指す本体を生かすため保持） */
    int nasts, capasts;
    int lines;       /* これまでに評価した行数 */
};

void *ev_repl_new(void) {
    EvRepl *r = (EvRepl *)calloc(1, sizeof(EvRepl));
    if (!r) exit(9);
    r->env = en_env_new(NULL);
    return (void *)r;
}

void ev_repl_free(void *rp) {
    EvRepl *r = (EvRepl *)rp;
    if (!r) return;
    for (int i = 0; i < r->nasts; i++) en_ast_free(r->asts[i]);
    free(r->asts);
    en_pool_free(&r->pool);
    en_env_free(r->env);
    free(r);
}

/* 溜めた構文木を覚えておく（手続きの本体がここを指している） */
static void ev_repl_keep(EvRepl *r, EnAst *a) {
    if (!a) return;
    if (r->nasts >= r->capasts) {
        int cap = r->capasts ? r->capasts * 2 : 16;
        r->asts = (EnAst **)realloc(r->asts, sizeof(EnAst *) * (size_t)cap);
        if (!r->asts) exit(9);
        r->capasts = cap;
    }
    r->asts[r->nasts++] = a;
}

/* 継続行が要るか（塊が閉じていないか）をざっと見る。
 * 完全な構文解析ではないが、対話では「開き」と「を おわる」の数が合うかで足りる。
 * 注意: 文字 「…」 の中の語は数えない（「くりかえす」という語を含む文字列で
 * 誤って継続行扱いになるのを防ぐ）。 */
int ev_repl_incomplete(const char *src) {
    if (!src) return 0;
    int opens = 0, closes = 0;
    const char *p = src;
    while (*p) {
        /* 文字 「…」 を丸ごと飛ばす */
        if ((unsigned char)p[0] == 0xE3 && (unsigned char)p[1] == 0x80 &&
            (unsigned char)p[2] == 0x8C) {      /* 「 = E3 80 8C */
            p += 3;
            while (*p) {
                if ((unsigned char)p[0] == 0xE3 && (unsigned char)p[1] == 0x80 &&
                    (unsigned char)p[2] == 0x8D) {  /* 」 = E3 80 8D */
                    p += 3;
                    break;
                }
                p++;
            }
            continue;
        }
        /* ＃ から行末までコメント */
        if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBC &&
            (unsigned char)p[2] == 0x83) {      /* ＃ = EF BC 83 */
            while (*p && *p != '\n') p++;
            continue;
        }
        if (strncmp(p, "を おわる", strlen("を おわる")) == 0) { closes++; p += strlen("を おわる"); continue; }
        if (strncmp(p, "かりに", strlen("かりに")) == 0) { opens++; p += strlen("かりに"); continue; }
        if (strncmp(p, "くりかえす", strlen("くりかえす")) == 0) { opens++; p += strlen("くりかえす"); continue; }
        if (strncmp(p, "しつらえる", strlen("しつらえる")) == 0) { opens++; p += strlen("しつらえる"); continue; }
        p++;
    }
    return opens > closes;
}

/* 一行（または溜めた複数行）を評価する。
 *   src : 評価するソース全文
 *   out : 最後の式の値（EnNode を不透明ポインタで返す。ev_node_release で捨てる）
 * 戻り値 1=成功 / 0=エラー（err に理由） */
int ev_repl_eval(void *rp, const char *src, void **out, char *err, size_t errlen) {
    EvRepl *r = (EvRepl *)rp;
    gm_zero(err, errlen);
    if (out) *out = NULL;
    if (!r) { gm_err(err, errlen, "縁切れ E-縁20: 対話の環境がありません"); return 0; }
    EnAst *prog = en_parse_program(src ? src : "", err, errlen);
    if (!prog) return 0;

    EnCtx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.global = r->env;
    EnNode *v = NULL;
    int ok = en_run_block(&ctx, r->env, prog, &v);
    if (ctx.store_open) gm_store_close(&ctx.store);

    /* 手続きの殻を対話の持ち物に移す（評価後に ctx.pool を捨てると殻が消えるため） */
    for (int i = 0; i < ctx.pool.n; i++) en_pool_add(&r->pool, ctx.pool.it[i]);
    free(ctx.pool.it);
    ctx.pool.n = ctx.pool.cap = 0;

    if (!ok) {
        en_ast_free(prog);
        if (v) en_release(v);
        if (!err[0]) gm_err(err, errlen, "%s", ctx.err[0] ? ctx.err : "縁切れ E-縁20: 実行に失敗しました");
        return 0;
    }
    ev_repl_keep(r, prog);      /* 殻が本体を指すので構文木は残す */
    r->lines++;
    if (out) *out = (void *)v; else if (v) en_release(v);
    return 1;
}

/* 評価結果を捨てる */
void ev_node_release(void *node) {
    if (node) en_release((EnNode *)node);
}

/* EnNode（数・文字・真偽・並び・連想）を人が読める一行にする。
 * 対話のプロンプトで値をそのまま見せるためのもの。 */
char *ev_show(const void *v) {
    GX g; gx_init(&g);
    en_show_node(&g, (const EnNode *)v, 0);
    return gx_take(&g);
}

/* ============ 六〜九、CLI・対話・HTTP・自己試験 ============ */
/* =====================================================================
 *  CLI と保存の実装
 *
 *  ここが提供する CLI（人間用の道具であり、言語の文法とは無関係）:
 *
 *    <exe> meta                     言語情報 JSON（キーは仕様で固定）
 *    <exe> tokens                   キーワード表 JSON（複数表記つき）
 *    <exe> builtins                 組込関数表 JSON（複数表記つき）
 *    <exe> programs                 プログラム表 JSON
 *    <exe> ast  <file|->            構文木を JSON で表示（機械可読）
 *    <exe> run  <file|-> [--fn F] [--req JSON]
 *                                   ソースを評価し、関数 F を呼んで JSON を出す
 *    <exe> page <route> [--req 'k=v']    前端：HTML を出す
 *    <exe> build [--dir web]        前端：各ルートの HTML を書き出す
 *    <exe> serve [--port N]         前端＋後端：HTTP サーバ
 *    <exe> selftest                 後端：言語実装の自己試験
 *
 *  URL 設計（serve）:
 *    /                     ルート一覧（解釈器が描く）
 *    /<route>?q=...        前端：その言語のプログラムが HTML を作る
 *    /api/<route>?...      API：同プログラムの api_<route>(req) を JSON で返す
 *    /raw/<route>          そのプログラムのソース（ブラウザの「原文」用）
 *    /meta /tokens /builtins /programs   言語情報（ブラウザの「言語」タブ用）
 * ===================================================================== */

/* ------------------------------------------------- CLI・保存・HTTP の実装 */
static const char *strcasestr_local(const char *hay, const char *needle) {
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nl) return p;
    }
    return NULL;
}

/* 共通小物 */
static void gm_url_decode(const char *s, GX *out) {
    for (size_t i = 0; s[i]; i++) {
        if (s[i] == '%' && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
            int hi = s[i + 1] <= '9' ? s[i + 1] - '0' : (tolower((unsigned char)s[i + 1]) - 'a' + 10);
            int lo = s[i + 2] <= '9' ? s[i + 2] - '0' : (tolower((unsigned char)s[i + 2]) - 'a' + 10);
            gx_putc(out, (char)((hi << 4) | lo));
            i += 2;
        } else if (s[i] == '+') {
            gx_putc(out, ' ');
        } else {
            gx_putc(out, s[i]);
        }
    }
}
static GJ *gm_parse_query(const char *q) {
    GJ *o = gj_obj();
    if (!q || !*q) return o;
    const char *p = q;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t len = amp ? (size_t)(amp - p) : strlen(p);
        const char *eq = memchr(p, '=', len);
        GX k, v; gx_init(&k); gx_init(&v);
        if (eq) {
            gm_url_decode(gm_dupn(p, (size_t)(eq - p)), &k);
            {
                char *tmp = gm_dupn(eq + 1, len - (size_t)(eq - p) - 1);
                gm_url_decode(tmp, &v);
                free(tmp);
            }
        } else {
            char *tmp = gm_dupn(p, len);
            gm_url_decode(tmp, &k);
            free(tmp);
        }
        gj_set(o, gx_str(&k), gj_str(gx_str(&v)));
        gx_free(&k); gx_free(&v);
        if (!amp) break;
        p = amp + 1;
    }
    return o;
}
static void gm_html_escape(GX *o, const char *s) {
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        switch (*p) {
            case '&': gx_puts(o, "&amp;"); break;
            case '<': gx_puts(o, "&lt;"); break;
            case '>': gx_puts(o, "&gt;"); break;
            case '"': gx_puts(o, "&quot;"); break;
            default: gx_putc(o, (char)*p);
        }
    }
}
static int gm_ends_with(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && strcmp(s + a - b, suf) == 0;
}
static char *gm_exe_dir(const char *argv0) {
    char buf[2048];
#ifdef _WIN32
    /* 可执行文件所在的那条道筋里可能带汉字，所以走宽字符 API 再转成 UTF-8 */
    {
        wchar_t wbuf[2048];
        DWORD n = GetModuleFileNameW(NULL, wbuf, (DWORD)(sizeof wbuf / sizeof wbuf[0]));
        if (n == 0 || n >= sizeof wbuf / sizeof wbuf[0]) {
            snprintf(buf, sizeof buf, ".");
        } else {
            int m = WideCharToMultiByte(CP_UTF8, 0, wbuf, (int)n, buf, (int)sizeof buf - 1, NULL, NULL);
            if (m <= 0) snprintf(buf, sizeof buf, ".");
            else buf[m] = 0;
        }
    }
#else
    if (argv0 && strchr(argv0, '/')) snprintf(buf, sizeof buf, "%s", argv0);
    else {
        ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
        if (n <= 0) snprintf(buf, sizeof buf, ".");
        else buf[n] = 0;
    }
#endif
    char *slash = strrchr(buf, '\\');
#ifdef _WIN32
    char *slash2 = strrchr(buf, '/');
    if (slash2 && (!slash || slash2 > slash)) slash = slash2;
#else
    slash = strrchr(buf, '/');
#endif
    if (slash) *slash = 0;
    return gm_dup(*buf ? buf : ".");
}
static int gm_isdir(const char *p) { return gm_isdir_utf8(p); }

/* ルート（プログラムと保存先の親）を探す。
 *
 * ここでも言語はアプリのディレクトリ名を知らない。目印は:
 *   - enishi.programs ファイル
 *   - programs/ ディレクトリ
 * どちらかがある場所をルートとみなす。環境変数 ENISHI_ROOT が最優先。 */
static int gm_sig_dir(const char *base) {
    char probe[2100];
    snprintf(probe, sizeof probe, "%s/enishi.programs", base);
    if (gm_file_exists_utf8(probe)) return 1;
    snprintf(probe, sizeof probe, "%s/programs", base);
    if (gm_isdir(probe)) return 1;
    return 0;
}

static char *gm_root_dir(const char *exedir) {
    /* 環境変数の道筋が UTF-8 でない場合（Windows の ANSI 環境変数など）は直す。
     * 直したもの・そのままの両方を試す。 */
    const char *envraw = getenv("ENISHI_ROOT");
    if (envraw && *envraw) {
        char *fixed = gm_u8_valid(envraw) ? NULL : gm_u8_repair(envraw);
        const char *tries[2];
        int nt = 0;
        tries[nt++] = envraw;
        if (fixed) tries[nt++] = fixed;
        for (int k = 0; k < nt; k++) {
            if (tries[k] && *tries[k] && gm_sig_dir(tries[k])) {
                char *ret = gm_dup(tries[k]);
                free(fixed);
                return ret;
            }
        }
        free(fixed);
    }
    char cand[2048];
    const char *bases[4];
    bases[0] = exedir;
    snprintf(cand, sizeof cand, "%s/..", exedir);
    bases[1] = cand;
    bases[2] = ".";
    bases[3] = "..";
    for (int i = 0; i < 4; i++) {
        if (gm_sig_dir(bases[i])) return gm_dup(bases[i]);
    }
    return gm_dup(exedir);
}

/* ------------------------------------------------- 前端：文書木 → HTML */
static const char *gm_meta_fields[] = {
    "lang", "native", "roman", "ext", "source_name", "tagline", "concept",
    "grammar", "value_model", "errors", "host_api", "block_style",
    "call_style", "index_base", "number_model", "storage_key", "glyph_family", NULL
};
static void gm_unknown_keys(GX *warn, const GJ *o, const char **allowed) {
    if (!o || o->k != GJ_OBJ) return;
    for (int i = 0; i < o->n; i++) {
        int found = 0;
        for (int j = 0; allowed[j]; j++) if (strcmp(o->key[i], allowed[j]) == 0) found = 1;
        if (!found) gx_printf(warn, "  - 未知键: %s\n", o->key[i]);
    }
}

static void gd_node(GX *h, const GJ *n, GX *log);

static void gd_children(GX *h, const GJ *n, GX *log) {
    GJ *ch = gj_get(n, "children");
    for (int i = 0; i < gj_len(ch); i++) gd_node(h, gj_at(ch, i), log);
}

static void gd_field(GX *h, const GJ *f) {
    const char *name = gj_gets(f, "name", "");
    const char *label = gj_gets(f, "label", name);
    const char *kind = gj_gets(f, "kind", "text");
    const char *value = gj_gets(f, "value", "");
    gx_puts(h, "<label class=\"f\"><span>");
    gm_html_escape(h, label);
    gx_puts(h, "</span>");
    if (strcmp(kind, "select") == 0) {
        gx_printf(h, "<select name=\"%s\">", name);
        GJ *opts = gj_get(f, "options");
        for (int i = 0; i < gj_len(opts); i++) {
            GJ *op = gj_at(opts, i);
            const char *ov = (op && op->k == GJ_STR) ? op->s : "";
            const char *ot = gj_gets(op, "label", ov);
            const char *val = gj_gets(op, "value", ov);
            gx_puts(h, "<option value=\"");
            gm_html_escape(h, val);
            gx_puts(h, "\"");
            if (strcmp(val, value) == 0) gx_puts(h, " selected");
            gx_puts(h, ">");
            gm_html_escape(h, ot);
            gx_puts(h, "</option>");
        }
        gx_puts(h, "</select>");
    } else if (strcmp(kind, "textarea") == 0) {
        gx_printf(h, "<textarea name=\"%s\" rows=\"4\">", name);
        gm_html_escape(h, value);
        gx_puts(h, "</textarea>");
    } else if (strcmp(kind, "number") == 0) {
        gx_printf(h, "<input type=\"number\" step=\"any\" name=\"%s\" value=\"", name);
        gm_html_escape(h, value);
        gx_puts(h, "\">");
    } else if (strcmp(kind, "hidden") == 0) {
        gx_printf(h, "<input type=\"hidden\" name=\"%s\" value=\"", name);
        gm_html_escape(h, value);
        gx_puts(h, "\">");
    } else {
        gx_printf(h, "<input type=\"text\" name=\"%s\" value=\"", name);
        gm_html_escape(h, value);
        gx_puts(h, "\">");
    }
    gx_puts(h, "</label>");
}

static void gd_node(GX *h, const GJ *n, GX *log) {
    if (!n) return;
    if (n->k == GJ_STR) { gm_html_escape(h, n->s); return; }
    if (n->k != GJ_OBJ) return;
    const char *t = gj_gets(n, "type", "p");
    if (strcmp(t, "h1") == 0) { gx_puts(h, "<h1>"); gm_html_escape(h, gj_gets(n, "text", "")); gx_puts(h, "</h1>"); return; }
    if (strcmp(t, "h2") == 0) { gx_puts(h, "<h2>"); gm_html_escape(h, gj_gets(n, "text", "")); gx_puts(h, "</h2>"); return; }
    if (strcmp(t, "h3") == 0) { gx_puts(h, "<h3>"); gm_html_escape(h, gj_gets(n, "text", "")); gx_puts(h, "</h3>"); return; }
    if (strcmp(t, "p") == 0)   { gx_puts(h, "<p>"); gm_html_escape(h, gj_gets(n, "text", "")); gx_puts(h, "</p>"); return; }
    if (strcmp(t, "muted") == 0) { gx_puts(h, "<p class=\"muted\">"); gm_html_escape(h, gj_gets(n, "text", "")); gx_puts(h, "</p>"); return; }
    if (strcmp(t, "hr") == 0)  { gx_puts(h, "<hr>"); return; }
    if (strcmp(t, "br") == 0)  { gx_puts(h, "<br>"); return; }
    if (strcmp(t, "code") == 0) {
        gx_puts(h, "<pre class=\"code\">"); gm_html_escape(h, gj_gets(n, "text", "")); gx_puts(h, "</pre>"); return;
    }
    if (strcmp(t, "raw") == 0) { gx_puts(h, gj_gets(n, "text", "")); return; }
    if (strcmp(t, "list") == 0) {
        gx_puts(h, "<ul>");
        GJ *items = gj_get(n, "items");
        for (int i = 0; i < gj_len(items); i++) {
            GJ *it = gj_at(items, i);
            gx_puts(h, "<li>");
            if (it && it->k == GJ_STR) gm_html_escape(h, it->s);
            else gd_node(h, it, log);
            gx_puts(h, "</li>");
        }
        gx_puts(h, "</ul>");
        return;
    }
    if (strcmp(t, "table") == 0) {
        gx_puts(h, "<table>");
        GJ *head = gj_get(n, "head");
        if (gj_len(head)) {
            gx_puts(h, "<thead><tr>");
            for (int i = 0; i < gj_len(head); i++) {
                GJ *c = gj_at(head, i);
                gx_puts(h, "<th>");
                if (c && c->k == GJ_STR) gm_html_escape(h, c->s); else gd_node(h, c, log);
                gx_puts(h, "</th>");
            }
            gx_puts(h, "</tr></thead>");
        }
        gx_puts(h, "<tbody>");
        GJ *rows = gj_get(n, "rows");
        for (int i = 0; i < gj_len(rows); i++) {
            gx_puts(h, "<tr>");
            GJ *row = gj_at(rows, i);
            for (int j = 0; j < gj_len(row); j++) {
                GJ *c = gj_at(row, j);
                gx_puts(h, "<td>");
                if (c && c->k == GJ_STR) gm_html_escape(h, c->s); else gd_node(h, c, log);
                gx_puts(h, "</td>");
            }
            gx_puts(h, "</tr>");
        }
        gx_puts(h, "</tbody></table>");
        return;
    }
    if (strcmp(t, "link") == 0) {
        gx_puts(h, "<a href=\"");
        gm_html_escape(h, gj_gets(n, "href", ""));
        gx_puts(h, "\">");
        gm_html_escape(h, gj_gets(n, "text", gj_gets(n, "href", "")));
        gx_puts(h, "</a>");
        return;
    }
    if (strcmp(t, "form") == 0) {
        gx_puts(h, "<form action=\"");
        gm_html_escape(h, gj_gets(n, "action", ""));
        gx_puts(h, "\" method=\"get\">");
        GJ *fields = gj_get(n, "fields");
        for (int i = 0; i < gj_len(fields); i++) gd_field(h, gj_at(fields, i));
        gx_puts(h, "<button type=\"submit\">");
        gm_html_escape(h, gj_gets(n, "submit", "送信"));
        gx_puts(h, "</button></form>");
        return;
    }
    if (strcmp(t, "card") == 0) {
        gx_puts(h, "<div class=\"card\">");
        const char *ct = gj_gets(n, "text", "");
        if (*ct) { gx_puts(h, "<h3>"); gm_html_escape(h, ct); gx_puts(h, "</h3>"); }
        gd_children(h, n, log);
        gx_puts(h, "</div>");
        return;
    }
    if (strcmp(t, "stack") == 0 || strcmp(t, "page") == 0) { gd_children(h, n, log); return; }
    if (strcmp(t, "row") == 0) {
        gx_puts(h, "<div class=\"row\">");
        gd_children(h, n, log);
        gx_puts(h, "</div>");
        return;
    }
    if (strcmp(t, "kv") == 0) {
        gx_puts(h, "<table class=\"kv\"><tbody>");
        GJ *items = gj_get(n, "items");
        for (int i = 0; i < gj_len(items); i++) {
            GJ *pair = gj_at(items, i);
            gx_puts(h, "<tr><th>");
            GJ *k = gj_at(pair, 0);
            if (k && k->k == GJ_STR) gm_html_escape(h, k->s); else gd_node(h, k, log);
            gx_puts(h, "</th><td>");
            GJ *v = gj_at(pair, 1);
            if (v && v->k == GJ_STR) gm_html_escape(h, v->s); else gd_node(h, v, log);
            gx_puts(h, "</td></tr>");
        }
        gx_puts(h, "</tbody></table>");
        return;
    }
    if (strcmp(t, "text") == 0) { gm_html_escape(h, gj_gets(n, "text", "")); return; }
    gx_printf(log, "  - 未知节点 type=%s\n", t);
    gx_puts(h, "<p class=\"muted\">[未対応ノード: ");
    gm_html_escape(h, t);
    gx_puts(h, "]</p>");
}

static const char *gm_css =
    ":root{--bg:#0f1115;--fg:#e8e8ea;--accent:#7aa2f7;--line:#2a2f3a}\n"
    "*{box-sizing:border-box}\n"
    "body{margin:0;padding:24px;background:var(--bg);color:var(--fg);"
    "font-family:'Yu Gothic UI','Meiryo',system-ui,sans-serif;line-height:1.7;max-width:960px}\n"
    "h1{font-size:24px;margin:.2em 0 .6em;border-bottom:2px solid var(--accent);padding-bottom:.3em}\n"
    "h2{font-size:19px;margin:1.4em 0 .5em;color:var(--accent)}\n"
    "h3{font-size:16px;margin:1em 0 .4em}\n"
    "a{color:var(--accent)}\n"
    ".muted{color:#8b93a7;font-size:13px}\n"
    ".card{border:1px solid var(--line);border-radius:10px;padding:14px 16px;margin:12px 0;background:#161a22}\n"
    ".row{display:flex;gap:16px;flex-wrap:wrap}\n"
    ".row>*{flex:1 1 240px}\n"
    "table{border-collapse:collapse;width:100%;margin:10px 0}\n"
    "th,td{border:1px solid var(--line);padding:6px 10px;text-align:left;vertical-align:top}\n"
    "th{background:#1c2230}\n"
    "form{border:1px solid var(--line);border-radius:10px;padding:14px;margin:12px 0;background:#161a22}\n"
    "label.f{display:flex;gap:10px;align-items:center;margin:6px 0}\n"
    "label.f>span{min-width:8em;color:#aab3c8}\n"
    "input,select,textarea{background:#0f1115;color:var(--fg);border:1px solid var(--line);"
    "border-radius:6px;padding:6px 8px;font:inherit}\n"
    "button{margin-top:10px;background:var(--accent);color:#0b0d12;border:0;border-radius:8px;"
    "padding:8px 18px;font:inherit;font-weight:700;cursor:pointer}\n"
    "pre.code{background:#0b0d12;border:1px solid var(--line);border-radius:8px;padding:12px;"
    "overflow-x:auto;font-family:Consolas,monospace;font-size:13px}\n"
    "ul{padding-left:1.4em}\n";

/* 文書（{status,title,doc} か素の文書）→ HTML */
static char *gd_page_html(const char *lang, const char *route, const GJ *res) {
    GX h, log; gx_init(&h); gx_init(&log);
    int status = 200;
    const char *title = "";
    const GJ *doc = NULL;
    if (res && res->k == GJ_OBJ) {
        status = (int)gj_getn(res, "status", 200);
        title = gj_gets(res, "title", "");
        doc = gj_get(res, "doc");
        if (!doc) doc = res;
    } else {
        doc = res;
    }
    gx_puts(&h, "<!doctype html><html lang=\"ja\"><head><meta charset=\"utf-8\">");
    gx_printf(&h, "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">");
    gx_printf(&h, "<title>");
    gm_html_escape(&h, *title ? title : route);
    gx_printf(&h, " ・ %s</title><style>", lang);
    gx_puts(&h, gm_css);
    gx_puts(&h, "</style></head><body>");
    gx_printf(&h, "<div class=\"muted\">%s / %s</div>", lang, route);
    if (doc) gd_node(&h, doc, &log);
    else gx_puts(&h, "<p class=\"muted\">（空の文書）</p>");
    gx_puts(&h, "<hr><div class=\"muted\">GOI host layer ・ ");
    gm_html_escape(&h, lang);
    gx_puts(&h, "</div></body></html>");
    (void)status;
    gx_free(&log);
    return gx_take(&h);
}

/* ------------------------------------------------- プログラムの所在 */
typedef struct {
    const char *route;
    char *file;
    char *api;
    char *page;
} GMRoute;

static int gm_routes(GMRoute *out, int max) {
    GJ *list = gm_programs();
    int n = 0;
    for (int i = 0; i < gj_len(list) && n < max; i++) {
        GJ *e = gj_at(list, i);
        const char *route = gj_gets(e, "route", "");
        const char *file = gj_gets(e, "file", "");
        if (!*route || !*file) continue;
        out[n].route = gm_dup(route);
        out[n].file = gm_dup(file);
        out[n].api = gm_dup(gj_gets(e, "api", ""));
        out[n].page = gm_dup(gj_gets(e, "page", ""));
        n++;
    }
    gj_free(list);
    return n;
}

static char *gm_prog_path(const char *root, const char *file) {
    GX g; gx_init(&g);
    gx_puts(&g, root);
    gx_putc(&g, '/');
    gx_puts(&g, file);
    return gx_take(&g);
}

/* ------------------------------------------------- ソースを評価して JSON */
static GJ *gm_eval_prog(const char *root, const char *file, const char *fn,
                        const GJ *req, char *err, size_t errlen) {
    char *path = gm_prog_path(root, file);
    char e1[512]; gm_zero(e1, sizeof e1);
    EvProg *p = ev_load(path, e1, sizeof e1);
    if (!p) {
        gm_err(err, errlen, "読み込み失敗 %s: %s", file, e1[0] ? e1 : "?");
        free(path);
        return NULL;
    }
    char e2[512]; gm_zero(e2, sizeof e2);
    GJ *v = ev_invoke(p, fn, req, e2, sizeof e2);
    ev_release(p);
    free(path);
    if (!v) {
        gm_err(err, errlen, "%s の実行失敗: %s", fn, e2[0] ? e2 : "?");
        return NULL;
    }
    return v;
}

/* ------------------------------------------------- CLI */
static void gm_print_json(const GJ *v) {
    char *s = gj_to_string(v);
    printf("%s\n", s);
    free(s);
}

static const char *gm_prog_meta_str(const char *key, const char *dflt) {
    static char *cached = NULL;
    static GJ *m = NULL;
    if (!cached) {
        const char *js = gm_meta();
        cached = gm_dup(js ? js : "{}");
        m = gj_parse(cached);
    }
    return gj_gets(m, key, dflt);
}

static int gm_cmd_ast(const char *root, const char *file) {
    char err[512]; gm_zero(err, sizeof err);
    char *src;
    if (strcmp(file, "-") == 0) {
        GX g; gx_init(&g);
        char buf[4096]; size_t n;
        while ((n = fread(buf, 1, sizeof buf, stdin)) > 0) gx_putn(&g, buf, n);
        src = gx_take(&g);
    } else {
        src = gm_read_file(file, NULL);
    }
    if (!src) { fprintf(stderr, "读不了: %s\n", file); return 2; }
    GJ *v = ev_ast(src, err, sizeof err);
    free(src);
    if (!v) { fprintf(stderr, "语法错误: %s\n", err); return 3; }
    gm_print_json(v);
    gj_free(v);
    return 0;
}

static int gm_cmd_run(const char *root, const char *file, const char *fn, const GJ *req) {
    char err[512]; gm_zero(err, sizeof err);
    char *src;
    if (strcmp(file, "-") == 0) {
        GX g; gx_init(&g);
        char buf[4096]; size_t n;
        while ((n = fread(buf, 1, sizeof buf, stdin)) > 0) gx_putn(&g, buf, n);
        src = gx_take(&g);
    } else {
        src = gm_read_file(file, NULL);
    }
    if (!src) { fprintf(stderr, "读不了: %s\n", file); return 2; }
    GJ *v = ev_eval(src, fn, req, err, sizeof err);
    free(src);
    if (!v) { fprintf(stderr, "执行错误: %s\n", err); return 3; }
    gm_print_json(v);
    gj_free(v);
    return 0;
}

/* ------------------------------------------------- 対話（REPL） */

/* 溜まっている行を評価して結果を出す。
 * 対話の 1 行ぶん、または継続行を貯め終わった塊を渡す。 */
static void gm_repl_show(void *repl, const char *src) {
    void *val = NULL;
    char err[512]; gm_zero(err, sizeof err);
    if (!ev_repl_eval(repl, src, &val, err, sizeof err)) {
        printf("%s\n", err);
        fflush(stdout);
        return;
    }
    char *s = ev_show(val);
    if (s && *s && strcmp(s, "（無縁）") != 0) printf("=> %s\n", s);
    free(s);
    ev_node_release(val);
    fflush(stdout);
}

/* 対話モード。
 *   stdin から 1 行ずつ読み、塊が閉じるまで継続行を貯めて評価する。
 *   ・変数も手続きも次の行に残る（環境がセッション中ずっと生きている）。
 *   ・「:quit」「:q」「終わり」で抜ける。「:help」で案内。 */
static int gm_cmd_repl(const char *root) {
    (void)root;
    void *repl = ev_repl_new();
    if (!repl) { fprintf(stderr, "无法启动交互模式\n"); return 2; }

    printf("縁 ENISHI 交互模式（%s）\n", gm_prog_meta_str("lang", "GOI"));
    printf("  一行一行输入，当场求值并显示结果。\n");
    printf("  变量与手続き会保留到下一行（例: 5 と 3 を たす を x に たのむ → x を かきだす）\n");
    printf("  「かりに」「くりかえす」「しつらえる」要等块闭合，会显示续行提示。\n");
    printf("  输入 :help 看帮助，:quit 退出。\n\n");

    GX buf; gx_init(&buf);          /* 継続行を貯める */
    char line[8192];
    int line_no = 0;
    for (;;) {
        printf(buf.n ? "  ... " : "%3d> ", line_no + 1);
        fflush(stdout);
        if (!fgets(line, sizeof line, stdin)) { printf("\n"); break; }
        /* 末尾の改行を落とす（\r\n も） */
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;

        /* コマンド行 */
        if (!buf.n) {
            if (!strcmp(line, ":quit") || !strcmp(line, ":q") ||
                !strcmp(line, "終わり") || !strcmp(line, "おわり")) break;
            if (!strcmp(line, ":help") || !strcmp(line, ":h")) {
                printf("\n  ── 交互操作 ──\n");
                printf("  :help    显示本帮助\n");
                printf("  :quit    退出（:q / 終わり 也可以）\n");
                printf("\n  ── 怎么写 ──\n");
                printf("  除此之外都是縁的表达式。块（かりに … を おわる）会等续行。\n");
                printf("  例: 5 と 3 を たす を こたえ に たのむ\n");
                printf("      ［1，2，3］ を x に たのむ\n");
                printf("      こたえ と 2 を かける\n");
                printf("      「こんにちは」 を な に たのむ\n");
                printf("\n  ── 交互模式以外的用法（在命令行里带参数）──\n");
                printf("  <程序> eval \"5 と 3 を たす\"    只求值一次并输出\n");
                printf("  <程序> run 文件.eni             执行一个縁文\n");
                printf("  <程序> ast 文件.eni             输出语法树 JSON\n");
                printf("  <程序> meta / tokens / builtins 语言信息 / 关键字表 / 内置表\n");
                printf("  <程序> programs                 程序表\n");
                printf("  <程序> doc <路由> / page <路由> 文書木 / HTML\n");
                printf("  <程序> serve --port 7101        起 HTTP 服务\n");
                printf("  <程序> selftest                 自检\n");
                printf("  （不带参数启动，就是这个交互模式）\n");
                fflush(stdout);
                continue;
            }
            if (!line[0]) continue;                 /* 空行は無視 */
        }

        if (buf.n) gx_putc(&buf, '\n');
        gx_puts(&buf, line);
        line_no++;

        /* 塊が閉じていないなら継続行を待つ */
        if (ev_repl_incomplete(gx_str(&buf))) continue;

        gm_repl_show(repl, gx_str(&buf));
        buf.n = 0;                                   /* 貯めた分を捨てる */
        if (line_no > 1000000) line_no = 0;
    }
    if (buf.n) gx_free(&buf); else gx_free(&buf);
    ev_repl_free(repl);
    printf("再见。\n");
    return 0;
}

/* 対話の一発版：引数の式を評価して結果だけ出す（パイプ・スクリプト向け） */
static int gm_cmd_eval_one(const char *expr, const char *json_out) {
    void *repl = ev_repl_new();
    if (!repl) return 2;
    void *val = NULL;
    char err[512]; gm_zero(err, sizeof err);
    int ok = ev_repl_eval(repl, expr, &val, err, sizeof err);
    if (!ok) {
        fprintf(stderr, "执行错误: %s\n", err);
        ev_repl_free(repl);
        return 3;
    }
    if (json_out) {
        char *s = ev_show(val);
        printf("%s\n", s ? s : "");
        free(s);
    } else {
        char *s = ev_show(val);
        printf("%s\n", s ? s : "");
        free(s);
    }
    ev_node_release(val);
    ev_repl_free(repl);
    return 0;
}

/* ------------------------------------------------- 前端：HTML を出す */

static int gm_cmd_page(const char *root, const char *route, const GJ *req) {
    GMRoute routes[32];
    int n = gm_routes(routes, 32);
    for (int i = 0; i < n; i++) {
        if (strcmp(routes[i].route, route) != 0) continue;
        char fn[128];
        snprintf(fn, sizeof fn, "%s", *routes[i].page ? routes[i].page : routes[i].route);
        char err[512]; gm_zero(err, sizeof err);
        GJ *v = gm_eval_prog(root, routes[i].file, fn, req, err, sizeof err);
        if (!v) {
            char *errname = gm_dup(err);
            GJ *doc = gj_obj();
            gj_set(doc, "type", gj_str("page"));
            GJ *kids = gj_arr();
            gj_push(kids, gj_str("実行時エラー"));
            gj_push(kids, gj_str(errname));
            gj_set(doc, "children", kids);
            GJ *wrapper = gj_obj();
            gj_set(wrapper, "status", gj_num(500));
            gj_set(wrapper, "title", gj_str("実行時エラー"));
            gj_set(wrapper, "doc", doc);
            char *html = gd_page_html(gm_prog_meta_str("lang", "GOI"), route, wrapper);
            printf("%s", html);
            free(html);
            gj_free(wrapper);
            free(errname);
            return 4;
        }
        char *html = gd_page_html(gm_prog_meta_str("lang", "GOI"), route, v);
        printf("%s", html);
        free(html);
        gj_free(v);
        return 0;
    }
    fprintf(stderr, "未知的路由: %s\n", route);
    return 2;
}

/* 前端：ページの「文書木」を JSON で返す（専用ブラウザ用） */
static int gm_cmd_doc(const char *root, const char *route, const GJ *req) {
    GMRoute routes[32];
    int n = gm_routes(routes, 32);
    for (int i = 0; i < n; i++) {
        if (strcmp(routes[i].route, route) != 0) continue;
        const char *fn = *routes[i].page ? routes[i].page : routes[i].route;
        char err[512]; gm_zero(err, sizeof err);
        GJ *v = gm_eval_prog(root, routes[i].file, fn, req, err, sizeof err);
        if (!v) {
            GJ *o = gj_obj();
            gj_set(o, "status", gj_num(500));
            gj_set(o, "title", gj_str("実行時エラー"));
            GJ *doc = gj_obj();
            GJ *kids = gj_arr();
            gj_push(kids, gj_str(err));
            gj_set(doc, "type", gj_str("page"));
            gj_set(doc, "children", kids);
            gj_set(o, "doc", doc);
            gm_print_json(o);
            gj_free(o);
            return 4;
        }
        gm_print_json(v);
        gj_free(v);
        return 0;
    }
    fprintf(stderr, "未知的路由: %s\n", route);
    return 2;
}

static char *gm_index_html(const char *root) {
    GMRoute routes[32];
    int n = gm_routes(routes, 32);
    GX h; gx_init(&h);
    const char *lang = gm_prog_meta_str("lang", "GOI");
    gx_puts(&h, "<!doctype html><html lang=\"ja\"><head><meta charset=\"utf-8\">");
    gx_printf(&h, "<title>%s</title><style>", lang);
    gx_puts(&h, gm_css);
    gx_puts(&h, "</style></head><body>");
    gx_printf(&h, "<h1>%s</h1>", gm_prog_meta_str("native", lang));
    gx_puts(&h, "<p class=\"muted\">");
    gm_html_escape(&h, gm_prog_meta_str("tagline", ""));
    gx_puts(&h, "</p>");
    gx_puts(&h, "<div class=\"card\"><h3>程序表</h3><ul>");
    for (int i = 0; i < n; i++) {
        gx_printf(&h, "<li><a href=\"/%s\">%s</a> <span class=\"muted\">%s ・ 源文: <a href=\"/raw/%s\">%s</a></span></li>",
                  routes[i].route, routes[i].route, routes[i].file, routes[i].route, routes[i].file);
    }
    gx_puts(&h, "</ul></div><div class=\"card\"><h3>语言信息</h3><ul>");
    gx_puts(&h, "<li><a href=\"/meta\">meta</a>（设计维度）</li>");
    gx_puts(&h, "<li><a href=\"/tokens\">tokens</a>（关键字与多种写法）</li>");
    gx_puts(&h, "<li><a href=\"/builtins\">builtins</a>（内置函数与多种写法）</li>");
    gx_puts(&h, "<li><a href=\"/programs\">programs</a></li>");
    gx_puts(&h, "</ul></div>");
    gx_printf(&h, "<hr><div class=\"muted\">根目录: %s</div></body></html>", root);
    (void)root;
    return gx_take(&h);
}

/* ディレクトリを（必要なら親も）作る。既にあれば成功扱い。
 * system("mkdir") は UTF-8 のパスを CP936 の cmd に渡して化けるので使わない。 */
static int gm_mkdir_p(const char *path) {
    if (!path || !*path) return 0;
    if (gm_isdir_utf8(path)) return 0;
    char buf[1200];
    snprintf(buf, sizeof buf, "%s", path);
    /* 末尾の余分な / を落とす */
    size_t n = strlen(buf);
    while (n > 1 && (buf[n - 1] == '/' || buf[n - 1] == '\\')) buf[--n] = 0;
    /* 親を先に作る */
    for (size_t i = 1; i < n; i++) {
        if (buf[i] == '/' || buf[i] == '\\') {
            char sep = buf[i];
            buf[i] = 0;
            if (*buf && !gm_isdir_utf8(buf)) gm_mkdir_utf8(buf);
            buf[i] = sep;
        }
    }
    return gm_mkdir_utf8(buf);
}

static int gm_cmd_build(const char *root, const char *outdir) {
    gm_mkdir_p(outdir);
    if (!gm_isdir_utf8(outdir)) {
        fprintf(stderr, "建不了目录: %s\n", outdir);
        return 3;
    }
    GX g; gx_init(&g);
    char *index = gm_index_html(root);
    gx_puts(&g, index);
    free(index);
    char path[1200];
    snprintf(path, sizeof path, "%s/index.html", outdir);
    if (!gm_write_file(path, gx_str(&g), g.n)) { fprintf(stderr, "写不了: %s\n", path); gx_free(&g); return 3; }
    gx_free(&g);
    GMRoute routes[32];
    int n = gm_routes(routes, 32);
    int bad = 0;
    for (int i = 0; i < n; i++) {
        GJ *req = gj_obj();
        char err[512]; gm_zero(err, sizeof err);
        GJ *v = gm_eval_prog(root, routes[i].file, routes[i].page, req, err, sizeof err);
        char *html;
        if (!v) {
            GX e; gx_init(&e);
            gx_printf(&e, "<!doctype html><meta charset=utf-8><h1>%s: %s</h1>", routes[i].route, err);
            html = gx_take(&e);
            bad++;
        } else {
            html = gd_page_html(gm_prog_meta_str("lang", "GOI"), routes[i].route, v);
            gj_free(v);
        }
        snprintf(path, sizeof path, "%s/%s.html", outdir, routes[i].route);
        if (!gm_write_file(path, html, strlen(html))) { fprintf(stderr, "写不了: %s\n", path); bad++; }
        free(html);
        gj_free(req);
    }
    printf("build: %d 个路由（失败 %d）→ %s\n", n, bad, outdir);
    return bad ? 4 : 0;
}

/* ------------------------------------------------- HTTP サーバ */
#ifdef _WIN32
#pragma comment(lib, "ws2_32.lib")
typedef int gm_sock;
#define GM_CLOSE closesocket
#define GM_BAD SOCKET_ERROR
#else
typedef int gm_sock;
#define GM_CLOSE close
#define GM_BAD (-1)
#endif

static void gm_http_respond(gm_sock c, int code, const char *ctype, const char *body, size_t blen) {
    GX h; gx_init(&h);
    gx_printf(&h, "HTTP/1.1 %d %s\r\n", code,
              code == 200 ? "OK" : code == 404 ? "Not Found" : code == 500 ? "Internal Server Error" : "Error");
    gx_printf(&h, "Content-Type: %s; charset=utf-8\r\n", ctype);
    gx_printf(&h, "Content-Length: %zu\r\n", blen);
    gx_puts(&h, "Connection: close\r\nCache-Control: no-store\r\n\r\n");
    send(c, gx_str(&h), (int)h.n, 0);
    if (blen) send(c, body, (int)blen, 0);
    gx_free(&h);
}

static void gm_http_json(gm_sock c, int code, const GJ *v) {
    char *s = gj_to_string(v);
    gm_http_respond(c, code, "application/json", s, strlen(s));
    free(s);
}
static void gm_http_text(gm_sock c, int code, const char *ctype, const char *text) {
    gm_http_respond(c, code, ctype, text, strlen(text));
}

static void gm_http_handle(gm_sock c, const char *root, const char *method,
                           const char *pathq, const char *body) {
    /* path と query を分ける */
    char path[1024];
    const char *q = strchr(pathq, '?');
    size_t plen = q ? (size_t)(q - pathq) : strlen(pathq);
    if (plen >= sizeof path) plen = sizeof path - 1;
    memcpy(path, pathq, plen);
    path[plen] = 0;
    GJ *req = gj_obj();
    if (q) {
        gj_free(req);
        req = gm_parse_query(q + 1);
    }
    if (body && *body) {
        GJ *b = gj_parse(body);
        if (b && b->k == GJ_OBJ) {
            for (int i = 0; i < b->n; i++) gj_set(req, b->key[i], b->it[i]);
            b->n = 0;
            gj_free(b);
        } else if (b) {
            gj_free(b);
        }
    }
    gj_set(req, "route", gj_str(path));
    gj_set(req, "method", gj_str(method));
    gj_set(req, "lang", gj_str(gm_prog_meta_str("lang", "GOI")));

    GMRoute routes[32];
    int n = gm_routes(routes, 32);

    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        char *html = gm_index_html(root);
        gm_http_text(c, 200, "text/html", html);
        free(html);
        gj_free(req);
        return;
    }
    if (strcmp(path, "/meta") == 0) {
        const char *js = gm_meta();
        GJ *v = gj_parse(js ? js : "{}");
        gm_http_json(c, 200, v ? v : gj_obj());
        gj_free(v); gj_free(req);
        return;
    }
    if (strcmp(path, "/tokens") == 0) { GJ *v = gm_tokens(); gm_http_json(c, 200, v); gj_free(v); gj_free(req); return; }
    if (strcmp(path, "/builtins") == 0) { GJ *v = gm_builtins(); gm_http_json(c, 200, v); gj_free(v); gj_free(req); return; }
    if (strcmp(path, "/programs") == 0) { GJ *v = gm_programs(); gm_http_json(c, 200, v); gj_free(v); gj_free(req); return; }

    if (strncmp(path, "/doc/", 5) == 0) {
        int which2 = -1;
        for (int i = 0; i < n; i++) if (strcmp(routes[i].route, path + 5) == 0) { which2 = i; break; }
        if (which2 < 0) { gj_free(req); gm_http_text(c, 404, "text/plain", "unknown route"); return; }
        const char *fn2 = *routes[which2].page ? routes[which2].page : routes[which2].route;
        char err2[512]; gm_zero(err2, sizeof err2);
        GJ *v2 = gm_eval_prog(root, routes[which2].file, fn2, req, err2, sizeof err2);
        if (!v2) {
            GJ *e2 = gj_obj();
            gj_set(e2, "status", gj_num(500));
            gj_set(e2, "title", gj_str("実行時エラー"));
            GJ *d2 = gj_obj();
            GJ *k2 = gj_arr();
            gj_push(k2, gj_str(err2));
            gj_set(d2, "type", gj_str("page"));
            gj_set(d2, "children", k2);
            gj_set(e2, "doc", d2);
            gm_http_json(c, 500, e2);
            gj_free(e2);
        } else {
            gm_http_json(c, 200, v2);
            gj_free(v2);
        }
        gj_free(req);
        return;
    }

    const char *route = NULL;
    const char *sub = path;
    int is_api = 0, is_raw = 0;
    if (strncmp(path, "/api/", 5) == 0) { is_api = 1; sub = path + 5; }
    else if (strncmp(path, "/raw/", 5) == 0) { is_raw = 1; sub = path + 5; }
    else if (path[0] == '/') sub = path + 1;
    for (int i = 0; i < n; i++) if (strcmp(routes[i].route, sub) == 0) { route = routes[i].route; break; }

    if (!route) {
        GJ *e = gj_obj();
        gj_set(e, "ok", gj_bool(0));
        gj_set(e, "error", gj_str("未知のルート"));
        gm_http_json(c, 404, e);
        gj_free(e); gj_free(req);
        return;
    }
    int which = 0;
    for (int i = 0; i < n; i++) if (strcmp(routes[i].route, route) == 0) { which = i; break; }

    if (is_raw) {
        char *p = gm_prog_path(root, routes[which].file);
        char *src = gm_read_file(p, NULL);
        free(p);
        if (!src) { gm_http_text(c, 404, "text/plain", "not found"); gj_free(req); return; }
        gm_http_text(c, 200, "text/plain", src);
        free(src); gj_free(req);
        return;
    }

    char err[512]; gm_zero(err, sizeof err);
    if (is_api) {
        const char *fn = routes[which].api;
        if (!*fn) { gj_free(req); gm_http_text(c, 404, "text/plain", "api 未定義"); return; }
        GJ *v = gm_eval_prog(root, routes[which].file, fn, req, err, sizeof err);
        if (!v) {
            GJ *e = gj_obj();
            gj_set(e, "ok", gj_bool(0));
            gj_set(e, "error", gj_str(err));
            gm_http_json(c, 500, e);
            gj_free(e);
        } else {
            gm_http_json(c, 200, v);
            gj_free(v);
        }
        gj_free(req);
        return;
    }
    {
        const char *fn = routes[which].page;
        if (!*fn) { gj_free(req); gm_http_text(c, 404, "text/plain", "page 未定義"); return; }
        GJ *v = gm_eval_prog(root, routes[which].file, fn, req, err, sizeof err);
        if (!v) {
            GJ *doc = gj_obj();
            GJ *kids = gj_arr();
            gj_push(kids, gj_str("実行時エラー"));
            gj_push(kids, gj_str(err));
            gj_set(doc, "type", gj_str("page"));
            gj_set(doc, "children", kids);
            GJ *w = gj_obj();
            gj_set(w, "status", gj_num(500));
            gj_set(w, "title", gj_str("実行時エラー"));
            gj_set(w, "doc", doc);
            char *html = gd_page_html(gm_prog_meta_str("lang", "GOI"), route, w);
            gm_http_respond(c, 500, "text/html", html, strlen(html));
            free(html); gj_free(w);
        } else {
            char *html = gd_page_html(gm_prog_meta_str("lang", "GOI"), route, v);
            gm_http_respond(c, 200, "text/html", html, strlen(html));
            free(html); gj_free(v);
        }
    }
    gj_free(req);
}

static int gm_serve(const char *root, int port) {
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { fprintf(stderr, "WSAStartup 失敗\n"); return 2; }
#endif
    gm_sock srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv == GM_BAD) { fprintf(stderr, "socket 失敗\n"); return 2; }
    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof yes);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(srv, (struct sockaddr *)&addr, sizeof addr) != 0) {
        fprintf(stderr, "端口 %d 绑定失败\n", port);
        return 3;
    }
    if (listen(srv, 16) != 0) { fprintf(stderr, "listen 失敗\n"); return 3; }
    printf("GOI serve: http://127.0.0.1:%d/  (%s)\n", port, gm_prog_meta_str("lang", "GOI"));
    fflush(stdout);
    for (;;) {
        struct sockaddr_in cli;
        socklen_t clen = sizeof cli;
        gm_sock c = accept(srv, (struct sockaddr *)&cli, &clen);
        if (c == GM_BAD) continue;
        char buf[65536];
        int got = 0;
        for (;;) {
            int r = recv(c, buf + got, (int)(sizeof buf - 1 - (size_t)got), 0);
            if (r <= 0) break;
            got += r;
            buf[got] = 0;
            if (strstr(buf, "\r\n\r\n")) break;
            if ((size_t)got >= sizeof buf - 1) break;
        }
        if (got <= 0) { GM_CLOSE(c); continue; }
        buf[got] = 0;
        char method[16] = "GET", pathq[1200] = "/";
        sscanf(buf, "%15s %1199s", method, pathq);
        int clen_hdr = 0;
        const char *cl = strcasestr_local(buf, "content-length:");
        if (cl) clen_hdr = atoi(cl + 15);
        const char *bstart = strstr(buf, "\r\n\r\n");
        char body[32768] = "";
        if (bstart) {
            bstart += 4;
            /* 已经跟请求头一起收到的正文 */
            int have = got - (int)(bstart - buf);
            if (have < 0) have = 0;
            int cap = (int)sizeof body - 1;
            int want = clen_hdr > 0 ? clen_hdr : have;
            if (want > cap) want = cap;
            int copy = have < want ? have : want;
            if (copy > 0) memcpy(body, bstart, (size_t)copy);
            /* 还没到齐的，继续收 */
            int guard = 0;
            while (copy < want && guard++ < 64) {
                int r = recv(c, body + copy, want - copy, 0);
                if (r <= 0) break;
                copy += r;
            }
            body[copy] = 0;
        }
        gm_http_handle(c, root, method, pathq, body);
        GM_CLOSE(c);
    }
    return 0;
}

/* ------------------------------------------------- 自己試験 */
static int gm_selftest_host(GX *out) {
    int fails = 0;
    /* JSON 往復 */
    GJ *o = gj_obj();
    gj_set(o, "a", gj_num(1.5));
    GJ *a = gj_arr();
    gj_push(a, gj_str("いち"));
    gj_push(a, gj_bool(1));
    gj_set(o, "list", a);
    char *s = gj_to_string(o);
    GJ *back = gj_parse(s);
    if (!back || gj_getn(back, "a", 0) != 1.5) {
        gx_printf(out, "[NG] JSON 往復: %s\n", s ? s : "(null)");
        fails++;
    }
    gj_free(back);
    free(s);
    gj_free(o);
    /* クエリ */
    GJ *q = gm_parse_query("a=1&b=%E3%81%AB&c=+x");
    if (strcmp(gj_gets(q, "b", ""), "に") != 0 || strcmp(gj_gets(q, "c", ""), " x") != 0) {
        gx_printf(out, "[NG] 查询串解析\n");
        fails++;
    }
    gj_free(q);
    /* ストア（自己試験用の一時表。アプリの保存先とは混ぜない） */
    GMStore st;
    char err[256]; gm_zero(err, sizeof err);
    gm_store_open(&st, "selftest/store", err, sizeof err);
    GJ *arr = gj_arr();
    GJ *rec = gj_obj();
    gj_set(rec, "id", gj_num(gm_store_next_id(arr)));
    gj_set(rec, "t", gj_str("試験"));
    gj_push(arr, rec);
    if (!gm_store_save_all(&st, "probe", arr, err, sizeof err)) { gx_printf(out, "[NG] 存盘写入: %s\n", err); fails++; }
    GJ *loaded = gm_store_load_all(&st, "probe", err, sizeof err);
    if (gj_len(loaded) != 1 || strcmp(gj_gets(gj_at(loaded, 0), "t", ""), "試験") != 0) {
        gx_printf(out, "[NG] 存盘读取\n");
        fails++;
    }
    gj_free(loaded);
    gj_free(arr);
    gm_store_close(&st);
    return fails;
}

static void gm_usage(const char *argv0) {
    fprintf(stderr,
        "用法: %s <命令> [参数]\n"
        "  （不带命令直接运行，进入交互模式）\n"
        "  repl                          交互模式（逐行求值，变量与手続き保留）\n"
        "  eval \"<表达式>\"               只求值一次并输出（适合脚本）\n"
        "  meta | tokens | builtins | programs\n"
        "  ast <文件|->                  输出语法树 JSON\n"
        "  run <文件|-> [--fn 函数名] [--req JSON|k=v&k=v]\n"
        "  doc  <路由> [--req k=v]       输出文書木 JSON（给专用浏览器用）\n"
        "  page <路由> [--req k=v]       输出渲染好的 HTML\n"
        "  build [--dir web]             导出静态站点\n"
        "  serve [--port 端口]           起 HTTP 服务\n"
        "  selftest                      自检\n", argv0);
}

/* 窓が一瞬で閉じてしまうのを防ぐ。
 *
 * 対話モードが「入力が即 EOF」で終わったときだけ呼ぶ。
 * Windows で双击した場合、コンソール窓は開くが、そのままでは
 * 利用者が何も読めないうちに閉じてしまうため、Enter を待つ。 */
static void gm_wait_close(void) {
#ifdef _WIN32
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (h == NULL || h == INVALID_HANDLE_VALUE) return;
    if (!GetConsoleMode(h, &mode)) return;    /* 端末が無いなら待てない */
#endif
    printf("\n（按回车键关闭窗口）");
    fflush(stdout);
    int ch;
    while ((ch = getchar()) != EOF && ch != '\n') { /* 行末まで捨てる */ }
}

/* コンソールの文字コードを UTF-8 に合わせる。
 *
 * この言語の出力は全部 UTF-8（日本語・中文）。ところが Windows のコンソールは
 * 既定で OEM コードページ（简体中文なら CP936＝GBK）なので、そのまま出すと
 *   こんにちは  →  銇撱倱銇°伅
 * のように化ける。起動時に出力コードページを UTF-8 に切り替え、終了時に戻す。
 *
 * ・パイプやファイルへのリダイレクト時はコンソールが無いので何もしない
 * ・戻しておかないと、同じ窓で動かしている他のプログラムの表示が崩れる */
static UINT g_saved_out_cp = 0;
static UINT g_saved_in_cp = 0;

static void gm_console_utf8_on(void) {
#ifdef _WIN32
    /* コンソールが本当にあるか確認する。
     * リダイレクトやパイプのときは GetConsoleWindow() が NULL を返すので、
     * その場合は何もしない（ファイルやパイプに余計なことをしない）。 */
    if (GetConsoleWindow() == NULL) return;
    g_saved_out_cp = GetConsoleOutputCP();
    g_saved_in_cp = GetConsoleCP();
    if (g_saved_out_cp != 0 && g_saved_out_cp != CP_UTF8) {
        SetConsoleOutputCP(CP_UTF8);
    }
    /* 入力も UTF-8 に。対話モードで日本語を打つときに効く */
    if (g_saved_in_cp != 0 && g_saved_in_cp != CP_UTF8) {
        SetConsoleCP(CP_UTF8);
    }
#endif
}

static void gm_console_restore(void) {
#ifdef _WIN32
    if (g_saved_out_cp && g_saved_out_cp != CP_UTF8) SetConsoleOutputCP(g_saved_out_cp);
    if (g_saved_in_cp && g_saved_in_cp != CP_UTF8) SetConsoleCP(g_saved_in_cp);
#endif
}

static void gm_console_utf8_on(void);      /* 下で定義 */
static void gm_console_restore(void);
static int gm_main_body(int argc, char **argv);

static int gm_main(int argc, char **argv) {
    gm_console_utf8_on();      /* 先に文字コードを合わせる（化け防止） */
    int rc_main = gm_main_body(argc, argv);
    gm_console_restore();
    return rc_main;
}

static int gm_main_body(int argc, char **argv) {
    /* 引数なし → 対話モード。
     *
     * ・双击          … コンソール窓が開き、そのまま対話に入る（窓は残る）
     * ・端末で無引数  … そのまま対話に入る（python などと同じ挙動）
     * ・パイプ入力    … 流し込んだ行を順に評価する
     *
     * 使い方の一覧は対話モードの :help で見られる。
     * 引数なしで「用法を出して終わる」旧挙動はやめた（双击で窓が消えるため）。 */
    if (argc < 2) {
        char *ed0 = gm_exe_dir(argv[0]);
        char *rt0 = gm_root_dir(ed0);
        gm_host_root = rt0;
        int rc0 = gm_cmd_repl(rt0);
        free(ed0);
        free(rt0);
        /* 入力が即 EOF だった（＝双击で窓だけ開いた）ときは閉じる前に待つ */
        gm_wait_close();
        return rc0;
    }

    /* コマンド行は OS の文字コードで届く（Windows なら CP932/CP936 等）。
     * ここで一度だけ UTF-8 に直しておく。以降、言語の実装も保存も全部 UTF-8 で扱える。
     * 直す必要が無い（既に UTF-8）ときは何もしない。 */
    for (int i = 1; i < argc; i++) {
        if (argv[i] && !gm_u8_valid(argv[i])) {
            char *fixed = gm_u8_repair(argv[i]);
            argv[i] = fixed;   /* 元のバッファは OS のものなので解放しない */
        }
    }

    char *exedir = gm_exe_dir(argv[0]);
    char *root = gm_root_dir(exedir);
    gm_host_root = root;      /* 言語の組込が data/ を開けるように */
    const char *cmd = argv[1];
    int rc = 0;

    if (strcmp(cmd, "repl") == 0) {
        rc = gm_cmd_repl(root);
    } else if (strcmp(cmd, "eval") == 0) {
        if (argc < 3) { gm_usage(argv[0]); rc = 1; }
        else rc = gm_cmd_eval_one(argv[2], NULL);
    } else if (strcmp(cmd, "meta") == 0) {
        const char *js = gm_meta();
        GJ *v = gj_parse(js ? js : "{}");
        GX warn; gx_init(&warn);
        gm_unknown_keys(&warn, v, (const char **)gm_meta_fields);
        if (warn.n) fprintf(stderr, "meta 警告:\n%s", gx_str(&warn));
        gx_free(&warn);
        gm_print_json(v ? v : gj_obj());
        gj_free(v);
    } else if (strcmp(cmd, "tokens") == 0) {
        GJ *v = gm_tokens(); gm_print_json(v); gj_free(v);
    } else if (strcmp(cmd, "builtins") == 0) {
        GJ *v = gm_builtins(); gm_print_json(v); gj_free(v);
    } else if (strcmp(cmd, "programs") == 0) {
        GJ *v = gm_programs(); gm_print_json(v); gj_free(v);
    } else if (strcmp(cmd, "ast") == 0) {
        if (argc < 3) { gm_usage(argv[0]); rc = 1; }
        else rc = gm_cmd_ast(root, argv[2]);
    } else if (strcmp(cmd, "run") == 0) {
        if (argc < 3) { gm_usage(argv[0]); rc = 1; }
        else {
            const char *fn = NULL; const char *reqs = NULL;
            for (int i = 3; i < argc; i++) {
                if (strcmp(argv[i], "--fn") == 0 && i + 1 < argc) fn = argv[++i];
                else if (strncmp(argv[i], "--fn=", 5) == 0) fn = argv[i] + 5;
                else if (strcmp(argv[i], "--req") == 0 && i + 1 < argc) reqs = argv[++i];
                else if (strncmp(argv[i], "--req=", 6) == 0) reqs = argv[i] + 6;
            }
            GJ *req = NULL;
            if (reqs) {
                req = gj_parse(reqs);
                if (!req) req = gm_parse_query(reqs);
            } else {
                req = gj_obj();
            }
            rc = gm_cmd_run(root, argv[2], fn, req);
            gj_free(req);
        }
    } else if (strcmp(cmd, "doc") == 0) {
        if (argc < 3) { gm_usage(argv[0]); rc = 1; }
        else {
            GJ *req = gj_obj();
            for (int i = 3; i < argc; i++) {
                if (strcmp(argv[i], "--req") == 0 && i + 1 < argc) {
                    gj_free(req);
                    req = gm_parse_query(argv[++i]);
                    if (!req) req = gj_obj();
                }
            }
            rc = gm_cmd_doc(root, argv[2], req);
            gj_free(req);
        }
    } else if (strcmp(cmd, "page") == 0) {
        if (argc < 3) { gm_usage(argv[0]); rc = 1; }
        else {
            GJ *req = gj_obj();
            for (int i = 3; i < argc; i++) {
                if (strcmp(argv[i], "--req") == 0 && i + 1 < argc) {
                    gj_free(req);
                    req = gm_parse_query(argv[++i]);
                    if (!req) req = gj_obj();
                }
            }
            rc = gm_cmd_page(root, argv[2], req);
            gj_free(req);
        }
    } else if (strcmp(cmd, "build") == 0) {
        const char *dir = "web";
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) dir = argv[i + 1];
            else if (strncmp(argv[i], "--dir=", 6) == 0) dir = argv[i] + 6;
        }
        char buf[1200];
        if (dir[0] == '/' || (dir[0] && dir[1] == ':')) snprintf(buf, sizeof buf, "%s", dir);
        else snprintf(buf, sizeof buf, "%s/%s", root, dir);
        rc = gm_cmd_build(root, buf);
    } else if (strcmp(cmd, "serve") == 0) {
        int port = 7000;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) port = atoi(argv[i + 1]);
            else if (strncmp(argv[i], "--port=", 7) == 0) port = atoi(argv[i] + 7);
        }
        rc = gm_serve(root, port);
    } else if (strcmp(cmd, "selftest") == 0) {
        GX out; gx_init(&out);
        int langfail = gm_selftest(&out);
        int hostfail = gm_selftest_host(&out);
        printf("%s\n", gx_str(&out));
        printf("语言自检: %d 项失败\n", langfail);
        printf("外部形式自检: %d 项失败\n", hostfail);
        printf("%s\n", (langfail == 0 && hostfail == 0) ? "结果: OK" : "结果: NG");
        rc = (langfail == 0 && hostfail == 0) ? 0 : 4;
        gx_free(&out);
    } else {
        gm_usage(argv[0]);
        rc = 1;
    }
    free(exedir);
    free(root);
    return rc;
}




int main(int argc, char **argv) { return gm_main(argc, argv); }

