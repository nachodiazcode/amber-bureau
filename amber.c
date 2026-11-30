/* amber — terminal ámbar que se queda programando.
   make && ./amber
   q o Ctrl-C para salir. --fast acelera la demo. */

#define _DARWIN_C_SOURCE
#define _XOPEN_SOURCE 700

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>

typedef struct { int r, g, b; } Rgb;

static const Rgb INK   = {255, 186, 64};
static const Rgb DIM   = {214, 146, 48};
static const Rgb HOT   = {255, 224, 150};
static const Rgb EDGE  = {255, 176, 48};
static const Rgb NIGHT = {58, 28, 0};
static const Rgb NIGHT2= {58, 28, 0};
static const Rgb PANEL = {102, 52, 0};
static const Rgb BLACK = {20, 8, 0};
static const Rgb GRID  = {176, 96, 24};

typedef struct {
    uint32_t cp;
    Rgb ink;
    Rgb paper;
} Cell;

enum { BOOT, DOSSIER, CODE, BUILD };

static Cell *grid;
static int rows, cols;
static struct termios old_term;
static int old_flags;
static int raw_on;
static volatile sig_atomic_t quit_flag;
static volatile sig_atomic_t winch_flag;
static int fast;
static int tick;
static const char AGENT_ID[] = "TVA";

static int phase;
static int wait_n;
static int boot_phase, boot_n;
static int dossier_n;
static int file_i, line_i, col_i, pausing;
static int junk_n, junk_have, deleting;
static char junk[4];
static int build_n, build_stage;
static char build[160];

static char *obuf;
static size_t olen, ocap;

typedef struct {
    const char *name;
    const char *const *lines;
} Source;

static const char *const FRAME_C[] = {
    "/* marco de la consola */",
    "",
    "static void box(int y, int x, int h, int w)",
    "{",
    "    if (h < 2 || w < 2)",
    "        return;",
    "",
    "    move(y, x);",
    "    addch('+');",
    "    for (int i = 0; i < w - 2; i++)",
    "        addch('-');",
    "    addch('+');",
    "",
    "    for (int row = 1; row < h - 1; row++) {",
    "        move(y + row, x);",
    "        addch('|');",
    "        move(y + row, x + w - 1);",
    "        addch('|');",
    "    }",
    "",
    "    move(y + h - 1, x);",
    "    addch('+');",
    "}",
    NULL
};

static const char *const CLOCK_C[] = {
    "/* agujas. 0 es arriba y crece en sentido horario */",
    "",
    "static int on_hand(double ang, double aim,",
    "                   double radius, double len)",
    "{",
    "    double d = fabs(ang - aim);",
    "",
    "    if (d > 3.1416)",
    "        d = 6.2832 - d;",
    "    if (radius > len)",
    "        return 0;",
    "    return d < 0.11;",
    "}",
    "",
    "static void stamp(char *dst, size_t n)",
    "{",
    "    time_t now = time(NULL);",
    "    struct tm local;",
    "",
    "    localtime_r(&now, &local);",
    "    strftime(dst, n, \"%H:%M:%S\", &local);",
    "}",
    NULL
};

static const char *const TYPER_C[] = {
    "/* pausa larga despues de una idea, corta en el espacio */",
    "",
    "static int pace(char ch)",
    "{",
    "    if (ch == ' ')",
    "        return 1;",
    "    if (ch == ',' || ch == ';')",
    "        return 4;",
    "    if (ch == '{' || ch == '}')",
    "        return 7;",
    "    return 2;",
    "}",
    "",
    "static void type_line(const char *src)",
    "{",
    "    for (int i = 0; src[i] != '\\0'; i++) {",
    "        putc(src[i], stdout);",
    "        fflush(stdout);",
    "        sleep_ms(pace(src[i]) * 40);",
    "    }",
    "}",
    NULL
};

static const char *const BUREAU_C[] = {
    "static void loop(void)",
    "{",
    "    for (;;) {",
    "        int key = read_key();",
    "",
    "        if (key == 'q' || key == 3)",
    "            break;",
    "",
    "        draw();",
    "        step();",
    "        sleep_ms(40);",
    "    }",
    "}",
    "",
    "int main(void)",
    "{",
    "    if (!isatty(STDOUT_FILENO))",
    "        return 1;",
    "",
    "    enter_raw();",
    "    loop();",
    "    leave_raw();",
    "    return 0;",
    "}",
    NULL
};

static const Source FILES[] = {
    {"src/frame.c", FRAME_C},
    {"src/clock.c", CLOCK_C},
    {"src/typer.c", TYPER_C},
    {"src/bureau.c", BUREAU_C},
    {NULL, NULL}
};

static void restore(void)
{
    if (!raw_on)
        return;
    raw_on = 0;
    fcntl(STDIN_FILENO, F_SETFL, old_flags);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &old_term);
    fputs("\033[?25h\033[?7h\033[0m\033]111\033\\\033[?1049l", stdout);
    fflush(stdout);
}

static void on_signal(int sig)
{
    if (sig == SIGWINCH)
        winch_flag = 1;
    else
        quit_flag = 1;
}

static void die(const char *msg)
{
    restore();
    fprintf(stderr, "amber: %s\n", msg);
    exit(1);
}

static void opush(const char *s, size_t n)
{
    if (olen + n + 1 > ocap) {
        size_t cap = ocap ? ocap * 2 : 4096;
        while (cap < olen + n + 1)
            cap *= 2;
        char *next = realloc(obuf, cap);
        if (!next)
            return;
        obuf = next;
        ocap = cap;
    }
    memcpy(obuf + olen, s, n);
    olen += n;
}

static void oputs(const char *s)
{
    opush(s, strlen(s));
}

static void measure(void)
{
    struct winsize ws;
    int r = 24, c = 80;

    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) {
        if (ws.ws_row > 0)
            r = ws.ws_row;
        if (ws.ws_col > 0)
            c = ws.ws_col;
    }
    if (r == rows && c == cols && grid)
        return;
    rows = r;
    cols = c;
    free(grid);
    grid = calloc((size_t)rows * (size_t)cols, sizeof(Cell));
    if (!grid)
        die("sin memoria");
}

static Rgb scan(int y)
{
    return (y & 1) ? NIGHT2 : NIGHT;
}

static void put(int y, int x, uint32_t cp, Rgb ink, Rgb paper)
{
    Cell *cell;

    if (y < 0 || x < 0 || y >= rows || x >= cols)
        return;
    cell = &grid[(size_t)y * (size_t)cols + x];
    cell->cp = cp ? cp : ' ';
    cell->ink = ink;
    cell->paper = paper;
}

static void fill(int y, int x, int h, int w, Rgb paper)
{
    for (int row = 0; row < h; row++)
        for (int col = 0; col < w; col++)
            put(y + row, x + col, ' ', DIM, paper);
}

static void text(int y, int x, const char *s, Rgb ink, Rgb paper)
{
    while (*s && x < cols) {
        put(y, x, (unsigned char)*s, ink, paper);
        s++;
        x++;
    }
}

static void frame(int y, int x, int h, int w, Rgb ink, Rgb paper)
{
    if (h < 2 || w < 2)
        return;
    put(y, x, '+', ink, paper);
    put(y, x + w - 1, '+', ink, paper);
    put(y + h - 1, x, '+', ink, paper);
    put(y + h - 1, x + w - 1, '+', ink, paper);
    for (int i = 1; i < w - 1; i++) {
        put(y, x + i, '-', ink, paper);
        put(y + h - 1, x + i, '-', ink, paper);
    }
    for (int i = 1; i < h - 1; i++) {
        put(y + i, x, '|', ink, paper);
        put(y + i, x + w - 1, '|', ink, paper);
    }
}

static void clear_screen(void)
{
    for (int y = 0; y < rows; y++) {
        Rgb paper = scan(y);
        for (int x = 0; x < cols; x++) {
            int dot = ((x % 4) == 2 && (y % 3) == 1);
            put(y, x, dot ? '.' : ' ', dot ? GRID : DIM, paper);
        }
    }
}

static int utf8(char *dst, uint32_t cp)
{
    if (cp < 0x80) {
        dst[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        dst[0] = (char)(0xC0 | (cp >> 6));
        dst[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    dst[0] = (char)(0xE0 | (cp >> 12));
    dst[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
    dst[2] = (char)(0x80 | (cp & 0x3F));
    return 3;
}

static int same_rgb(Rgb a, Rgb b)
{
    return a.r == b.r && a.g == b.g && a.b == b.b;
}

static void present(void)
{
    char seq[64], bytes[4];
    Rgb ink = {-1, -1, -1};
    Rgb paper = {-1, -1, -1};

    olen = 0;
    for (int y = 0; y < rows; y++) {
        char cup[24];

        snprintf(cup, sizeof cup, "\033[%d;1H", y + 1);
        oputs(cup);
        for (int x = 0; x < cols; x++) {
            Cell *cell = &grid[(size_t)y * (size_t)cols + x];
            uint32_t cp = cell->cp ? cell->cp : ' ';
            int n;

            if (!same_rgb(ink, cell->ink) || !same_rgb(paper, cell->paper)) {
                ink = cell->ink;
                paper = cell->paper;
                snprintf(seq, sizeof seq,
                         "\033[38;2;%d;%d;%dm\033[48;2;%d;%d;%dm",
                         ink.r, ink.g, ink.b, paper.r, paper.g, paper.b);
                oputs(seq);
            }
            n = utf8(bytes, cp);
            opush(bytes, (size_t)n);
        }
    }
    oputs("\033[?25l");
    fwrite(obuf, 1, olen, stdout);
    fflush(stdout);
}

static void now_parts(struct tm *local)
{
    time_t now = time(NULL);
    localtime_r(&now, local);
}

static void clock_at(int y0, int x0, int h, int w)
{
    struct tm local;
    double cx, cy, rx, ry;
    double sec, minute, hour;

    if (h < 5 || w < 9)
        return;
    now_parts(&local);
    cx = (w - 1) / 2.0;
    cy = (h - 1) / 2.0;
    rx = cx * 0.98;
    ry = cy * 0.98;
    sec = local.tm_sec * (3.141592653589793 / 30.0);
    minute = (local.tm_min + local.tm_sec / 60.0) * (3.141592653589793 / 30.0);
    hour = ((local.tm_hour % 12) + local.tm_min / 60.0) * (3.141592653589793 / 6.0);

    for (int y = 0; y < h; y++) {
        Rgb paper = scan(y0 + y);

        for (int x = 0; x < w; x++) {
            double nx = (x - cx) / rx;
            double ny = (y - cy) / ry;
            double radius = hypot(nx, ny);
            double ang = atan2(nx, -ny);
            double hands[3] = {sec, minute, hour};
            double reach[3] = {0.78, 0.60, 0.38};
            double thick[3] = {0.045, 0.10, 0.15};
            uint32_t ch = 0;
            Rgb ink = DIM;

            if (ang < 0)
                ang += 6.283185307179586;
            if (radius < 0.12) {
                put(y0 + y, x0 + x, 'o', HOT, paper);
                continue;
            }
            if (radius > 0.90 && radius < 1.04) {
                ch = '.';
                ink = EDGE;
            }
            for (int i = 2; i >= 0; i--) {
                double hx = sin(hands[i]);
                double hy = -cos(hands[i]);
                double dot = nx * hx + ny * hy;
                double cross = fabs(nx * hy - ny * hx);

                if (dot > 0.08 && dot < reach[i] && cross < thick[i]) {
                    ch = i == 0 ? '.' : '#';
                    ink = i == 0 ? DIM : (i == 1 ? INK : HOT);
                }
            }
            if (ch)
                put(y0 + y, x0 + x, ch, ink, paper);
        }
    }
}

static int line_count(const char *const *lines)
{
    int n = 0;
    while (lines[n])
        n++;
    return n;
}

static int is_kw(const char *s, int n)
{
    static const char *words[] = {
        "if", "else", "for", "while", "return", "static", "const",
        "void", "int", "char", "struct", "unsigned", "break",
        "typedef", "sizeof", "switch", "case", "do", "double",
        "size_t", "time_t", NULL
    };

    for (int i = 0; words[i]; i++) {
        if ((int)strlen(words[i]) == n && memcmp(s, words[i], (size_t)n) == 0)
            return 1;
    }
    return 0;
}

static void paint_code(int y, int x, const char *s, int n, int max_x)
{
    int comment = -1;
    Rgb paper = scan(y);

    for (int k = 0; k + 1 < n; k++) {
        if (s[k] == '/' && s[k + 1] == '/') {
            comment = k;
            break;
        }
    }
    for (int i = 0; i < n && x < max_x; ) {
        if (comment >= 0 && i >= comment) {
            put(y, x++, (unsigned char)s[i], DIM, paper);
            i++;
            continue;
        }
        if (s[i] == '"') {
            put(y, x++, '"', HOT, paper);
            i++;
            while (i < n && s[i] != '"' && x < max_x)
                put(y, x++, (unsigned char)s[i++], HOT, paper);
            if (i < n && s[i] == '"' && x < max_x) {
                put(y, x++, '"', HOT, paper);
                i++;
            }
            continue;
        }
        if (isalpha((unsigned char)s[i]) || s[i] == '_') {
            int j = i;
            int kw;

            while (j < n && (isalnum((unsigned char)s[j]) || s[j] == '_'))
                j++;
            kw = is_kw(s + i, j - i);
            while (i < j && x < max_x)
                put(y, x++, (unsigned char)s[i++], kw ? HOT : INK, paper);
            continue;
        }
        put(y, x++, (unsigned char)s[i], INK, paper);
        i++;
    }
}

static void footer(const char *left)
{
    char clock[16];
    char buf[180];
    struct tm local;
    int room;
    Rgb paper;

    if (rows < 2)
        return;
    paper = scan(rows - 2);
    now_parts(&local);
    strftime(clock, sizeof clock, "%H:%M:%S", &local);
    room = cols - 28;
    if (room < 0)
        room = 0;
    if (room > (int)sizeof buf - 1)
        room = (int)sizeof buf - 1;
    snprintf(buf, sizeof buf, "%.*s", room, left ? left : "");
    text(rows - 2, 2, buf, DIM, paper);
    if (cols > 24)
        text(rows - 2, cols - 20, "q salir", DIM, paper);
    text(rows - 2, cols - 2 - (int)strlen(clock), clock, INK, paper);
}

static void draw_small(void)
{
    const char *msg = "Agranda la ventana";
    int x = (cols - (int)strlen(msg)) / 2;
    int y = rows / 2;

    clear_screen();
    frame(0, 0, rows, cols, EDGE, scan(0));
    text(y, x < 1 ? 1 : x, msg, HOT, scan(y));
    footer("");
}

static void field_line(int y, int x, int w, const char *label, const char *value)
{
    char shown[80];
    int n = value ? (int)strlen(value) : 0;
    Rgb paper = PANEL;

    if (w > 88)
        w = 88;
    if (n > w - 2)
        n = w - 2;
    fill(y, x, 2, w, paper);
    text(y, x, label, DIM, paper);
    put(y + 1, x, '[', EDGE, paper);
    put(y + 1, x + w - 1, ']', EDGE, paper);
    for (int i = 0; i < w - 2; i++)
        put(y + 1, x + 1 + i, '.', DIM, paper);
    memcpy(shown, value, (size_t)n);
    shown[n] = '\0';
    text(y + 1, x + 1, shown, HOT, paper);
}

static const char *slice(const char *src, int n, char *dst, size_t cap)
{
    int len = src ? (int)strlen(src) : 0;

    if (n < 0)
        n = 0;
    if (n > len)
        n = len;
    if ((size_t)n >= cap)
        n = (int)cap - 1;
    memcpy(dst, src, (size_t)n);
    dst[n] = '\0';
    return dst;
}

static void draw_boot(void)
{
    char agent[16], clearance[16], pass[16];
    int card_w = cols * 2 / 5;
    int card_h = 18;

    if (card_w < 46)
        card_w = 46;
    if (card_w > 68)
        card_w = 68;
    if (card_w > cols - 4)
        card_w = cols - 4;
    int x, y;
    int agent_n = 0, clear_n = 0, pass_n = 0;
    Rgb paper;

    if (card_h > rows - 2)
        card_h = rows - 2;
    x = (cols - card_w) / 2;
    y = (rows - card_h) / 2;
    if (x < 1)
        x = 1;
    if (y < 1)
        y = 1;

    if (boot_phase > 1)
        agent_n = (int)strlen(AGENT_ID);
    else if (boot_phase == 1)
        agent_n = boot_n;
    if (boot_phase > 3)
        clear_n = 4;
    else if (boot_phase == 3)
        clear_n = boot_n;
    if (boot_phase > 5)
        pass_n = 6;
    else if (boot_phase == 5)
        pass_n = boot_n;

    slice(AGENT_ID, agent_n, agent, sizeof agent);
    slice("B-07", clear_n, clearance, sizeof clearance);
    slice("******", pass_n, pass, sizeof pass);

    clear_screen();
    frame(0, 0, rows, cols, EDGE, scan(0));
    paper = PANEL;
    fill(y, x, card_h, card_w, paper);
    frame(y, x, card_h, card_w, EDGE, paper);
    text(y + 1, x + (card_w - 21) / 2, "A M B E R   B U R E A U", HOT, paper);
    field_line(y + 3, x + 3, card_w - 6, "AGENT ID", agent);
    field_line(y + 6, x + 3, card_w - 6, "CLEARANCE", clearance);
    field_line(y + 9, x + 3, card_w - 6, "PASSWORD", pass);

    {
        int bx = x + (card_w - 8) / 2;
        int by = y + 13;
        Rgb ink = boot_phase >= 7 ? BLACK : HOT;
        Rgb key = boot_phase >= 7 ? HOT : BLACK;

        if (by + 2 < y + card_h) {
            fill(by, bx, 3, 8, key);
            frame(by, bx, 3, 8, EDGE, key);
            text(by + 1, bx + 3, "OK", ink, key);
        }
    }
    if (cols >= 118 && rows >= 30)
        clock_at(y + 2, x + card_w + 4, 13, 26);
    footer("ENTRADA");
}

static void badge(int y, int x)
{
    static const char *rows_art[] = {
        "##########",
        "##  ##  ##",
        "# ##  ## #",
        "# ###### #",
        "## #  # ##",
        "#  #  #  #",
        "##########"
    };

    for (int row = 0; row < 7; row++) {
        for (int col = 0; rows_art[row][col]; col++) {
            uint32_t ch = rows_art[row][col] == '#' ? '#' : ' ';
            put(y + row, x + col, ch, INK, PANEL);
        }
    }
}

static void draw_dossier(void)
{
    char count[16], built[16], title[64];
    struct tm local;
    int lines = line_count(FILES[file_i].lines);
    int clock_h = rows - 8;
    int clock_w;

    if (clock_h > 18)
        clock_h = 18;
    if (clock_h < 9)
        clock_h = 9;
    clock_w = clock_h * 2;
    int fx = 16;
    int fw = 28;

    now_parts(&local);
    strftime(built, sizeof built, "%d.%m.%Y", &local);
    snprintf(count, sizeof count, "%d", lines);
    snprintf(title, sizeof title, "STATUS: ACTIVE");

    clear_screen();
    frame(0, 0, rows, cols, EDGE, scan(0));
    text(1, 2, title, HOT, scan(1));
    text(1, 22, "MISSION INFO", INK, scan(1));
    for (int x = 1; x < cols - 1; x++)
        put(2, x, '-', EDGE, scan(2));

    fill(3, 2, 9, 12, PANEL);
    frame(3, 2, 9, 12, EDGE, PANEL);
    badge(4, 3);
    text(12, 2, AGENT_ID, HOT, scan(12));
    text(13, 2, "B-07", DIM, scan(13));

    if (fx + fw > cols - clock_w - 4)
        fw = cols - clock_w - fx - 4;
    if (fw < 16) {
        fx = 2;
        fw = cols / 2;
        clock_w = 0;
    }
    field_line(4, fx, fw, "FILE", FILES[file_i].name);
    field_line(7, fx, fw, "LINES", count);
    field_line(10, fx, fw, "BUILT", built);

    if (clock_w > 8 && fx + fw + 2 + clock_w < cols - 1)
        clock_at(3, cols - clock_w - 2, clock_h, clock_w);
    footer("FICHA");
}

static void visible_line(char *dst, size_t cap)
{
    const char *src = FILES[file_i].lines[line_i];
    size_t n = 0;

    dst[0] = '\0';
    if (!src)
        return;
    n = (size_t)col_i;
    if (n > strlen(src))
        n = strlen(src);
    if (n >= cap)
        n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
    if (junk_have > 0 && n + (size_t)junk_have < cap - 1) {
        memcpy(dst + n, junk, (size_t)junk_have);
        dst[n + (size_t)junk_have] = '\0';
    }
}

static void draw_code(void)
{
    char head[80], num[8], vis[160];
    const char *status = phase == BUILD ? "COMPILING" : "WRITING";
    int top = 3;
    int bottom = rows - 3;
    int view = bottom - top;
    int first = 0;
    int max_x = cols - 2;

    if (view < 1)
        view = 1;
    if (line_i >= view)
        first = line_i - view + 2;

    clear_screen();
    frame(0, 0, rows, cols, EDGE, scan(0));
    snprintf(head, sizeof head, "AMBER BUREAU");
    text(1, 2, head, HOT, scan(1));
    text(1, 16, FILES[file_i].name, INK, scan(1));
    text(1, cols - 12, status, HOT, scan(1));
    for (int x = 1; x < cols - 1; x++)
        put(2, x, '-', EDGE, scan(2));

    for (int row = 0; row < view; row++) {
        int li = first + row;
        const char *src = FILES[file_i].lines[li];
        int y = top + row;
        int n;

        if (!src || y >= bottom)
            break;
        if (phase == CODE && li > line_i)
            break;
        snprintf(num, sizeof num, "%3d", li + 1);
        text(y, 2, num, DIM, scan(y));
        if (phase == BUILD || li < line_i) {
            paint_code(y, 7, src, (int)strlen(src), max_x);
        } else if (li == line_i && phase == CODE) {
            visible_line(vis, sizeof vis);
            n = (int)strlen(vis);
            paint_code(y, 7, vis, n, max_x);
            if (((tick / 6) & 1) == 0 && 7 + n < max_x)
                put(y, 7 + n, '#', HOT, scan(y));
        }
    }

    if (phase == BUILD) {
        char line[180];
        int n = build_n;
        if (n > (int)strlen(build))
            n = (int)strlen(build);
        snprintf(line, sizeof line, "%.*s%s", n, build, build_stage >= 2 ? "   ok" : "");
        footer(line);
    } else {
        int total = 0;
        int done = 0;
        int width = 18;
        int fill_n;
        int xbar;

        for (int i = 0; FILES[file_i].lines[i]; i++)
            total += (int)strlen(FILES[file_i].lines[i]) + 1;
        for (int i = 0; i < line_i; i++)
            done += (int)strlen(FILES[file_i].lines[i]) + 1;
        done += col_i;
        if (total < 1)
            total = 1;
        fill_n = done * width / total;
        if (fill_n > width)
            fill_n = width;
        xbar = 16;
        footer("escribiendo");
        for (int i = 0; i < width; i++)
            put(rows - 2, xbar + i, i < fill_n ? '#' : '-',
                i < fill_n ? HOT : DIM, scan(rows - 2));
    }
}

static void draw(void)
{
    if (rows < 22 || cols < 70) {
        draw_small();
        return;
    }
    if (phase == BOOT)
        draw_boot();
    else if (phase == DOSSIER)
        draw_dossier();
    else
        draw_code();
}

static void boot_reset(void)
{
    phase = BOOT;
    boot_phase = 0;
    boot_n = 0;
    wait_n = fast ? 2 : 14;
    file_i = 0;
}

static void arm_junk(void)
{
    const char *next = FILES[file_i].lines[line_i];

    junk_n = 0;
    junk_have = 0;
    deleting = 0;
    if (next && strlen(next) > 12 && (rand() % 6) == 0)
        junk_n = 1;
}

static void step_boot(void)
{
    const char *word = NULL;

    if (wait_n > 0) {
        wait_n--;
        return;
    }
    if (boot_phase == 1)
        word = AGENT_ID;
    else if (boot_phase == 3)
        word = "B-07";
    else if (boot_phase == 5)
        word = "******";

    if (word) {
        if (word[boot_n]) {
            boot_n++;
            wait_n = fast ? 0 : 2;
            return;
        }
        boot_phase++;
        boot_n = 0;
        wait_n = fast ? 2 : 12;
        return;
    }
    if (boot_phase < 7) {
        boot_phase++;
        boot_n = 0;
        wait_n = boot_phase == 7 ? (fast ? 4 : 16) : 0;
        return;
    }
    phase = DOSSIER;
    dossier_n = 0;
    file_i = 0;
}

static void step_dossier(void)
{
    int need = fast ? 16 : 240;

    if (++dossier_n >= need) {
        phase = CODE;
        line_i = 0;
        col_i = 0;
        pausing = 0;
        wait_n = fast ? 1 : 6;
        arm_junk();
    }
}

static int pace_of(char ch)
{
    if (fast)
        return 0;
    if (ch == ' ')
        return 1;
    if (ch == ',' || ch == ';')
        return 3;
    if (ch == '{' || ch == '}')
        return 5;
    return 2;
}

static void start_build(void)
{
    snprintf(build, sizeof build, "cc -std=c11 -Wall -O2 -o bureau %s",
             FILES[file_i].name);
    build_n = 0;
    build_stage = 0;
    wait_n = 0;
    phase = BUILD;
}

static void step_code(void)
{
    const char *src = FILES[file_i].lines[line_i];

    if (wait_n > 0) {
        wait_n--;
        return;
    }
    if (!src) {
        start_build();
        return;
    }
    if (junk_n > 0) {
        junk[junk_have] = (char)('a' + (rand() % 26));
        junk_have++;
        junk_n--;
        if (junk_n == 0)
            deleting = junk_have;
        wait_n = fast ? 0 : 1;
        return;
    }
    if (deleting > 0) {
        if (junk_have > 0)
            junk_have--;
        deleting--;
        wait_n = fast ? 0 : 1;
        return;
    }
    if (col_i < (int)strlen(src)) {
        char ch = src[col_i++];
        wait_n = pace_of(ch);
        return;
    }
    if (!pausing) {
        pausing = 1;
        wait_n = fast ? 0 : (src[0] ? 6 : 10);
        return;
    }
    pausing = 0;
    line_i++;
    col_i = 0;
    arm_junk();
}

static void step_build(void)
{
    if (wait_n > 0) {
        wait_n--;
        return;
    }
    if (build_stage == 0) {
        if (build[build_n]) {
            build_n++;
            wait_n = fast ? 0 : 1;
            return;
        }
        build_stage = 1;
        wait_n = fast ? 2 : 10;
        return;
    }
    if (build_stage == 1) {
        build_stage = 2;
        wait_n = fast ? 4 : 18;
        return;
    }
    file_i++;
    if (!FILES[file_i].name) {
        boot_reset();
        return;
    }
    phase = DOSSIER;
    dossier_n = 0;
    line_i = 0;
    col_i = 0;
    pausing = 0;
}

static void step(void)
{
    if (rows < 22 || cols < 70)
        return;
    if (phase == BOOT)
        step_boot();
    else if (phase == DOSSIER)
        step_dossier();
    else if (phase == CODE)
        step_code();
    else
        step_build();
}

static int read_quit(void)
{
    char buf[16];
    ssize_t n;

    if (quit_flag)
        return 1;
    n = read(STDIN_FILENO, buf, sizeof buf);
    if (n < 0)
        return 0;
    for (ssize_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)buf[i];
        if (ch == 'q' || ch == 'Q' || ch == 3)
            return 1;
    }
    return 0;
}

static void enter_raw(void)
{
    struct termios next;
    struct sigaction sa;

    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO))
        die("hace falta una terminal");

    if (tcgetattr(STDIN_FILENO, &old_term) != 0)
        die("no pude leer la terminal");
    next = old_term;
    next.c_lflag &= ~(ICANON | ECHO);
    next.c_cc[VMIN] = 0;
    next.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &next) != 0)
        die("no pude ajustar la terminal");

    old_flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    fcntl(STDIN_FILENO, F_SETFL, old_flags | O_NONBLOCK);
    raw_on = 1;
    atexit(restore);

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGWINCH, &sa, NULL);

    fputs("\033[?1049h\033[?25l\033[?7l\033]11;#120a00\033\\", stdout);
    fflush(stdout);
    measure();
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--fast") == 0)
            fast = 1;
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            fprintf(stderr, "uso: ./amber [--fast]\n      q para salir\n");
            return 0;
        } else {
            fprintf(stderr, "amber: opcion desconocida %s\n", argv[i]);
            return 1;
        }
    }
    if (getenv("AMBER_FAST"))
        fast = 1;

    srand((unsigned)time(NULL));
    enter_raw();
    boot_reset();

    while (!quit_flag) {
        if (winch_flag)
            winch_flag = 0;
        measure();
        tick++;
        draw();
        present();
        if (read_quit())
            break;
        step();
        {
            struct timespec ts;
            int ms = fast ? 8 : 40;
            ts.tv_sec = 0;
            ts.tv_nsec = (long)ms * 1000000L;
            while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
                if (quit_flag)
                    break;
            }
        }
    }
    restore();
    return 0;
}
