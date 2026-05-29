#define _GNU_SOURCE

#include <X11/XKBlib.h>
#include <X11/Xlib.h>
#include <X11/Xproto.h>
#include <X11/keysym.h>
#include <X11/extensions/record.h>
#include <X11/extensions/XTest.h>

#include <ctype.h>
#include <locale.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_STROKES 256
#define RSHIFT_TAP_MAX_MS 350
#define SWWORD_VERSION "0.3.1"

typedef struct {
    KeyCode keycode;
    int shift;
} Stroke;

typedef struct {
    Stroke items[MAX_STROKES];
    size_t count;
} StrokeSeq;

typedef struct {
    int group_a;
    int group_b;
    KeySym hotkey_sym;
    KeyCode hotkey_code;
    KeyCode rshift_code;
    StrokeSeq current;
    StrokeSeq committed;
    Stroke delim;
    int have_committed;
    int have_delim;
    int injecting;
    long long inject_guard_until_ms;
    int debug_keys;
    int last_group;
    int rshift_down;
    int rshift_used_with_other;
    long long rshift_down_ms;
} AppState;

static Display *control_dpy = NULL;
static Display *data_dpy = NULL;
static XRecordContext record_ctx = 0;
static int g_debug_event_budget = 100;
static AppState g = {
    .group_a = 0,
    .group_b = 1,
    .hotkey_sym = XK_Alt_R,
    .last_group = 0,
};

static void dbg(const char *fmt, ...)
{
    if (!g.debug_keys) {
        return;
    }

    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "swword[debug]: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static const char *safe_sym_name(KeySym sym)
{
    const char *name = XKeysymToString(sym);
    return name != NULL ? name : "<NoSymbol>";
}

static void dbg_seq(const char *name, const StrokeSeq *seq)
{
    dbg("%s.count=%zu", name, seq->count);
    for (size_t i = 0; i < seq->count; ++i) {
        dbg("%s[%zu]={keycode=%u shift=%d}",
            name,
            i,
            (unsigned int)seq->items[i].keycode,
            seq->items[i].shift);
    }
}

static long long monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + (long long)ts.tv_nsec / 1000000LL;
}

static void fatal(const char *msg)
{
    fprintf(stderr, "swword: %s\n", msg);
    exit(EXIT_FAILURE);
}

static void seq_clear(StrokeSeq *seq)
{
    seq->count = 0;
}

static void seq_copy(StrokeSeq *dst, const StrokeSeq *src)
{
    *dst = *src;
}

static void seq_pop(StrokeSeq *seq)
{
    if (seq->count > 0) {
        seq->count--;
    }
}

static void seq_push(StrokeSeq *seq, Stroke stroke)
{
    if (seq->count >= MAX_STROKES) {
        memmove(seq->items, seq->items + 1, (MAX_STROKES - 1) * sizeof(seq->items[0]));
        seq->count = MAX_STROKES - 1;
    }

    seq->items[seq->count++] = stroke;
}

static int is_cyrillic_keysym(KeySym sym)
{
    const char *name = XKeysymToString(sym);
    return name != NULL && strncmp(name, "Cyrillic_", 9) == 0;
}

static int is_word_keysym(KeySym sym)
{
    if (sym == NoSymbol) {
        return 0;
    }

    if (sym >= 0x20 && sym <= 0x7e) {
        return isalnum((unsigned char)sym) || sym == '-' || sym == '\'';
    }

    return is_cyrillic_keysym(sym);
}

static int is_delimiter_keysym(KeySym sym)
{
    if (sym == XK_space || sym == XK_Return || sym == XK_Tab || sym == XK_KP_Space) {
        return 1;
    }

    if (sym >= 0x20 && sym <= 0x7e) {
        return !is_word_keysym(sym);
    }

    return 0;
}

static void send_stroke(Stroke stroke)
{
    KeyCode shift_code = XKeysymToKeycode(control_dpy, XK_Shift_L);

    if (stroke.shift && shift_code != 0) {
        XTestFakeKeyEvent(control_dpy, shift_code, True, CurrentTime);
    }

    XTestFakeKeyEvent(control_dpy, stroke.keycode, True, CurrentTime);
    XTestFakeKeyEvent(control_dpy, stroke.keycode, False, CurrentTime);

    if (stroke.shift && shift_code != 0) {
        XTestFakeKeyEvent(control_dpy, shift_code, False, CurrentTime);
    }
}

static void replay_seq(const StrokeSeq *seq)
{
    for (size_t i = 0; i < seq->count; ++i) {
        send_stroke(seq->items[i]);
    }
}

static int seq_len(const StrokeSeq *seq)
{
    return (int)seq->count;
}

static void toggle_layout_group(const char *reason)
{
    XkbStateRec state;
    int current_group = g.last_group;

    if (XkbGetState(control_dpy, XkbUseCoreKbd, &state)) {
        current_group = state.group;
    }

    int target_group = (current_group == g.group_a) ? g.group_b : g.group_a;
    dbg("layout toggle: reason=%s current=%d target=%d",
        reason,
        current_group,
        target_group);

    if (target_group == current_group) {
        return;
    }

    XkbLockGroup(control_dpy, XkbUseCoreKbd, target_group);
    XSync(control_dpy, False);

    g.last_group = target_group;
}

static void convert_last_word(void)
{
    const StrokeSeq *word = NULL;
    int use_delim = 0;

    if (g.current.count > 0) {
        word = &g.current;
    } else if (g.have_committed) {
        word = &g.committed;
        use_delim = g.have_delim;
    }

    if (word == NULL || word->count == 0) {
        dbg("convert: skipped (no word)");
        return;
    }

    XkbStateRec state;
    int current_group = g.last_group;
    if (XkbGetState(control_dpy, XkbUseCoreKbd, &state)) {
        current_group = state.group;
    } else {
        dbg("convert: XkbGetState failed, fallback current_group=%d", current_group);
    }

    int target_group = (current_group == g.group_a) ? g.group_b : g.group_a;
    dbg("convert: source=%s len=%zu use_delim=%d current_group=%u target_group=%d",
        (word == &g.current) ? "current" : "committed",
        word->count,
        use_delim,
        (unsigned int)current_group,
        target_group);
    dbg_seq("convert.word", word);
    g.injecting = 1;
    if (target_group != current_group) {
        XkbLockGroup(control_dpy, XkbUseCoreKbd, target_group);
        XSync(control_dpy, False);

        XkbStateRec after_lock;
        int lock_ok = 0;
        if (XkbGetState(control_dpy, XkbUseCoreKbd, &after_lock)) {
            lock_ok = (after_lock.group == target_group);
            dbg("convert: after XkbLockGroup group=%u ok=%d",
                (unsigned int)after_lock.group,
                lock_ok);
        } else {
            dbg("convert: XkbGetState failed after XkbLockGroup");
        }

        if (!lock_ok && g.hotkey_code != 0) {
            dbg("convert: fallback layout switch by hotkey keycode=%u",
                (unsigned int)g.hotkey_code);
            XTestFakeKeyEvent(control_dpy, g.hotkey_code, True, CurrentTime);
            XTestFakeKeyEvent(control_dpy, g.hotkey_code, False, CurrentTime);
            XSync(control_dpy, False);
        }

        g.last_group = target_group;
    }

    int backspaces = seq_len(word) + (use_delim ? 1 : 0);
    dbg("convert: backspaces=%d", backspaces);

    for (int i = 0; i < backspaces; ++i) {
        XTestFakeKeyEvent(control_dpy, XKeysymToKeycode(control_dpy, XK_BackSpace), True, CurrentTime);
        XTestFakeKeyEvent(control_dpy, XKeysymToKeycode(control_dpy, XK_BackSpace), False, CurrentTime);
    }

    replay_seq(word);
    if (use_delim) {
        dbg("convert: replaying delimiter keycode=%u shift=%d",
            (unsigned int)g.delim.keycode,
            g.delim.shift);
        send_stroke(g.delim);
    }

    XSync(control_dpy, False);
    usleep(1000);
    g.injecting = 0;
    g.inject_guard_until_ms = monotonic_ms() + 250;
}

static void process_keypress(KeyCode keycode, unsigned int state_mask)
{
    /* XTEST-generated events observed on this stack carry 0x2000 in state. */
    const unsigned int xtest_state_mask = 0x2000U;

    if (g.injecting) {
        dbg("keypress ignored (injecting): keycode=%u state=0x%x",
            (unsigned int)keycode,
            state_mask);
        return;
    }

    if ((state_mask & xtest_state_mask) != 0U && monotonic_ms() < g.inject_guard_until_ms) {
        dbg("keypress ignored (xtest-state): keycode=%u state=0x%x",
            (unsigned int)keycode,
            state_mask);
        return;
    }

    if (keycode == g.rshift_code) {
        g.rshift_down = 1;
        g.rshift_used_with_other = 0;
        g.rshift_down_ms = monotonic_ms();
        dbg("keypress: rshift down");
        return;
    }

    if (g.rshift_down) {
        g.rshift_used_with_other = 1;
    }

    int shift = (state_mask & ShiftMask) ? 1 : 0;
    KeySym sym_a = XkbKeycodeToKeysym(control_dpy, keycode, g.group_a, shift);
    KeySym sym_b = XkbKeycodeToKeysym(control_dpy, keycode, g.group_b, shift);
    KeySym sym = sym_a;
    int sym_group = g.group_a;
    int word_a = is_word_keysym(sym_a);
    int word_b = is_word_keysym(sym_b);
    int delim_a = is_delimiter_keysym(sym_a);
    int delim_b = is_delimiter_keysym(sym_b);

    if (keycode == g.hotkey_code) {
        dbg("keypress: hotkey matched by keycode=%u (%s)",
            (unsigned int)keycode,
            safe_sym_name(g.hotkey_sym));
        convert_last_word();
        return;
    }

    if (word_b && !word_a) {
        sym = sym_b;
        sym_group = g.group_b;
    } else if (delim_b && !delim_a) {
        sym = sym_b;
        sym_group = g.group_b;
    } else if ((word_a && word_b) || (delim_a && delim_b)) {
        if (g.last_group == g.group_b) {
            sym = sym_b;
            sym_group = g.group_b;
        }
    }

    g.last_group = sym_group;
    dbg("keypress: keycode=%u state=0x%x group_guess=%d shift=%d sym=%s sym_a=%s sym_b=%s",
        (unsigned int)keycode,
        state_mask,
        sym_group,
        shift,
        safe_sym_name(sym),
        safe_sym_name(sym_a),
        safe_sym_name(sym_b));

    if (sym == XK_BackSpace || keycode == XKeysymToKeycode(control_dpy, XK_BackSpace)) {
        if (g.current.count > 0) {
            seq_pop(&g.current);
            dbg("keypress: backspace pop current -> %zu", g.current.count);
            dbg_seq("current", &g.current);
        }
        return;
    }

    if ((state_mask & (ControlMask | Mod1Mask | Mod3Mask | Mod4Mask)) != 0U) {
        dbg("keypress: ignored modified combo keycode=%u state=0x%x",
            (unsigned int)keycode,
            state_mask);
        return;
    }

    Stroke stroke = {
        .keycode = keycode,
        .shift = shift,
    };

    if (is_word_keysym(sym)) {
        seq_push(&g.current, stroke);
        g.have_committed = 0;
        g.have_delim = 0;
        dbg("keypress: word append -> current=%zu", g.current.count);
        dbg_seq("current", &g.current);
        return;
    }

    if (is_delimiter_keysym(sym)) {
        dbg("keypress: delimiter (%s)", safe_sym_name(sym));
        if (g.current.count > 0) {
            seq_copy(&g.committed, &g.current);
            g.have_committed = 1;
            g.delim = stroke;
            g.have_delim = 1;
            seq_clear(&g.current);
            dbg("keypress: commit current->committed committed=%zu",
                g.committed.count);
            dbg_seq("committed", &g.committed);
        } else if (g.have_committed) {
            g.delim = stroke;
            g.have_delim = 1;
            dbg("keypress: updated trailing delimiter keycode=%u shift=%d",
                (unsigned int)g.delim.keycode,
                g.delim.shift);
        }
        return;
    }

    dbg("keypress: ignored non-word/non-delimiter sym=%s", safe_sym_name(sym));
}

static void process_keyrelease(KeyCode keycode, unsigned int state_mask)
{
    const unsigned int xtest_state_mask = 0x2000U;

    if (g.injecting) {
        return;
    }

    if ((state_mask & xtest_state_mask) != 0U && monotonic_ms() < g.inject_guard_until_ms) {
        return;
    }

    if (keycode != g.rshift_code) {
        return;
    }

    long long held_ms = monotonic_ms() - g.rshift_down_ms;
    int is_tap = g.rshift_down && !g.rshift_used_with_other && held_ms >= 0 && held_ms <= RSHIFT_TAP_MAX_MS;

    dbg("keyrelease: rshift up held_ms=%lld used_with_other=%d tap=%d",
        held_ms,
        g.rshift_used_with_other,
        is_tap);

    g.rshift_down = 0;
    g.rshift_used_with_other = 0;

    if (is_tap) {
        toggle_layout_group("rshift-tap");
    }
}

static void record_callback(XPointer priv, XRecordInterceptData *hook)
{
    (void)priv;
    const size_t data_bytes = hook->data_len * 4U;

    if (g.debug_keys && g_debug_event_budget > 0) {
        const unsigned char raw_type =
            (hook->category == XRecordFromServer && data_bytes >= sizeof(xEvent))
                ? (((xEvent *)hook->data)->u.u.type & 0x7f)
                : 0;
        dbg("record: category=%u data_len_words=%u data_len_bytes=%zu raw_type=%u",
            (unsigned int)hook->category,
            (unsigned int)hook->data_len,
            data_bytes,
            (unsigned int)raw_type);
        g_debug_event_budget--;
    }

    if (hook->category == XRecordFromServer && data_bytes >= sizeof(xEvent)) {
        xEvent *ev = (xEvent *)hook->data;
        unsigned char type = ev->u.u.type & 0x7f;
        if (type == KeyPress) {
            process_keypress(ev->u.u.detail, ev->u.keyButtonPointer.state);
        } else if (type == KeyRelease) {
            process_keyrelease(ev->u.u.detail, ev->u.keyButtonPointer.state);
        }
    }

    XRecordFreeData(hook);
}

static void usage(const char *argv0)
{
    fprintf(stderr,
    "Usage: %s [--hotkey Alt_R] [--group-a N] [--group-b N] [--debug-keys] [--version]\n",
        argv0);
}

static KeySym parse_keysym(const char *name)
{
    KeySym sym = XStringToKeysym(name);
    if (sym == NoSymbol) {
        fprintf(stderr, "swword: unknown keysym '%s'\n", name);
        exit(EXIT_FAILURE);
    }
    return sym;
}

static void *record_thread_main(void *arg)
{
    (void)arg;
    XRecordEnableContext(data_dpy, record_ctx, record_callback, NULL);
    return NULL;
}

int main(int argc, char **argv)
{
    setlocale(LC_CTYPE, "");

    if (!XInitThreads()) {
        fatal("failed to initialize Xlib threading");
    }

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--hotkey") == 0 && i + 1 < argc) {
            g.hotkey_sym = parse_keysym(argv[++i]);
        } else if (strcmp(argv[i], "--group-a") == 0 && i + 1 < argc) {
            g.group_a = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--group-b") == 0 && i + 1 < argc) {
            g.group_b = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--debug-keys") == 0) {
            g.debug_keys = 1;
        } else if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            printf("swword %s\n", SWWORD_VERSION);
            return EXIT_SUCCESS;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return EXIT_SUCCESS;
        } else {
            usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    sigset_t sigset;
    sigemptyset(&sigset);
    sigaddset(&sigset, SIGINT);
    sigaddset(&sigset, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &sigset, NULL) != 0) {
        fatal("failed to block signals");
    }

    control_dpy = XOpenDisplay(NULL);
    data_dpy = XOpenDisplay(NULL);
    if (!control_dpy || !data_dpy) {
        fatal("cannot open X display");
    }

    g.hotkey_code = XKeysymToKeycode(control_dpy, g.hotkey_sym);
    if (g.hotkey_code == 0) {
        fatal("hotkey is not mapped on this keyboard");
    }

    g.rshift_code = XKeysymToKeycode(control_dpy, XK_Shift_R);
    if (g.rshift_code == 0) {
        fatal("Shift_R is not mapped on this keyboard");
    }

    int major = 0;
    int minor = 0;
    if (!XRecordQueryVersion(control_dpy, &major, &minor)) {
        fatal("XRecord is not available");
    }

    XRecordRange *range = XRecordAllocRange();
    if (!range) {
        fatal("failed to allocate XRecord range");
    }
    range->device_events.first = KeyPress;
    range->device_events.last = KeyRelease;

    XRecordClientSpec clients = XRecordAllClients;
    record_ctx = XRecordCreateContext(control_dpy, 0, &clients, 1, &range, 1);
    XFree(range);

    if (!record_ctx) {
        fatal("failed to create XRecord context");
    }

    /*
     * The context is created on control_dpy and enabled on data_dpy.
     * Flush the create request first so the server knows about the context
     * before the second connection tries to enable it.
     */
    XSync(control_dpy, False);

    fprintf(stderr, "swword %s: hotkey=%s group-a=%d group-b=%d\n",
            SWWORD_VERSION,
            XKeysymToString(g.hotkey_sym), g.group_a, g.group_b);
    dbg("debug enabled");

    pthread_t record_thread;
    if (pthread_create(&record_thread, NULL, record_thread_main, NULL) != 0) {
        fatal("failed to start record thread");
    }

    int sig = 0;
    if (sigwait(&sigset, &sig) == 0) {
        dbg("signal received: %d", sig);
        XRecordDisableContext(control_dpy, record_ctx);
        XSync(control_dpy, False);
    }

    pthread_join(record_thread, NULL);

    XRecordFreeContext(control_dpy, record_ctx);
    XCloseDisplay(data_dpy);
    XCloseDisplay(control_dpy);
    return EXIT_SUCCESS;
}
