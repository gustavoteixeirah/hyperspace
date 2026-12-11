// clip-keeperd: gerenciador de clipboard do X11 (iniciado pelo dotfiles/bin/clip-keeper).
//
// No X11 o que você copia fica no programa que copiou, e quem cola pede para esse programa. Se ele engasga
// (ex.: Ghostty com muita saída), quem cola (Chrome, Teams web, qualquer app) congela esperando; se ele
// fecha, o conteúdo some. Este daemon resolve as duas coisas:
//
//   CLIPBOARD (Ctrl+C / Ctrl+V): assim que alguém copia, ele busca TODOS os formatos oferecidos (texto, HTML,
//     imagem, arquivos...) e passa a ser o dono. Daí em diante toda colagem é atendida por ele, na hora,
//     em qualquer tamanho: conteúdo grande vai em pedaços (protocolo INCR). Imagem: guarda só um formato
//     (image/png se houver), porque cada formato extra é convertido na hora pelo app de origem.
//   PRIMARY (seleção do mouse / clique do meio): guarda o texto, mas só assume quando o dono fecha.
//     Assumir na hora apagaria o destaque da seleção na janela de origem.
//
// Tudo fica na memória, nada vai para o disco. Log (só formatos e tamanhos, nunca o conteúdo) em stderr
// com CLIP_KEEPER_DEBUG=1.
// Compilar: gcc -O2 -o clip-keeperd clip-keeperd.c -lX11 -lXfixes
#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/extensions/Xfixes.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <time.h>

#define FETCH_IDLE_TIMEOUT 10.0               // s sem progresso numa busca: desiste daquele formato
#define XFER_IDLE_TIMEOUT 30.0                // s sem o app que cola pedir o próximo pedaço: desiste
#define MAX_TOTAL (1024UL * 1024 * 1024)      // teto de memória por cópia (1 GiB)
#define CHUNK (64 * 1024)                     // tamanho de cada pedaço no INCR
#define MAX_TARGETS 64
#define MAX_XFERS 64
#define NPROPS 16

enum { CLIP = 0, PRI = 1 };

static Display *d;
static Window W;
static int dbg;
static size_t incr_threshold;
static Atom selatom[2], A_TARGETS, A_TIMESTAMP, A_MULTIPLE, A_SAVE_TARGETS, A_DELETE, A_INSERT_PROPERTY,
    A_INSERT_SELECTION, A_LENGTH, A_INCR, A_UTF8, A_TEXT, A_TEXT_PLAIN, A_TEXT_PLAIN_UTF8, A_TIMEPROP,
    props[NPROPS];
static int nextprop;

static void logm(const char *fmt, ...) {
    if (!dbg) return;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    fprintf(stderr, "%02d:%02d:%02d.%03ld ", tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static const char *sname(int sel) { return sel == CLIP ? "clipboard" : "primary"; }

// janela de quem cola some no meio da transferência etc.: não é motivo para morrer
static int xerr(Display *dd, XErrorEvent *e) {
    (void)dd;
    logm("erro X ignorado: código %d, request %d", e->error_code, e->request_code);
    return 0;
}

// ---- conteúdo guardado ---------------------------------------------------------------------------
// Dados como o Xlib entrega: no formato 32 cada item é um long (8 bytes no x86_64), e é assim que o
// XChangeProperty espera receber de volta.
typedef struct {
    Atom target, type;
    int format;
    unsigned char *data;
    unsigned long nitems;
} Item;

typedef struct {
    Item v[MAX_TARGETS];
    int n;
    size_t bytes;
} Store;

static size_t elsize(int fmt) { return fmt == 8 ? 1 : fmt == 16 ? sizeof(short) : sizeof(long); }

static void store_free(Store *s) {
    for (int i = 0; i < s->n; i++) free(s->v[i].data);
    s->n = 0;
    s->bytes = 0;
}

static Store cur[2];   // o que servimos quando somos donos
static int owned[2];
static Time owntime[2];
static int pending[2]; // o dono mudou e falta buscar

// ---- busca do conteúdo no dono atual -------------------------------------------------------------
static struct {
    int active, sel, stage; // stage 0 = pedindo TARGETS, 1 = pedindo os formatos
    Atom prop;              // propriedade da nossa janela usada nesta etapa
    Atom targets[MAX_TARGETS];
    int ntargets, idx, first_only;
    int incr;
    Item acc;               // formato sendo montado em pedaços (INCR)
    double deadline;
    Store got;
} F;

static void start_next(void);

static Atom fresh_prop(void) { return props[nextprop++ % NPROPS]; }

static void request(Atom target) {
    F.prop = fresh_prop();
    XDeleteProperty(d, W, F.prop);
    XConvertSelection(d, selatom[F.sel], target, F.prop, W, CurrentTime);
    F.deadline = now() + FETCH_IDLE_TIMEOUT;
}

// Hora do servidor X para o XSetSelectionOwner (o ICCCM pede uma hora de verdade, não CurrentTime):
// escreve 0 bytes numa propriedade nossa e lê a hora do PropertyNotify.
static Bool is_timeprop(Display *dd, XEvent *e, XPointer arg) {
    (void)dd;
    (void)arg;
    return e->type == PropertyNotify && e->xproperty.window == W && e->xproperty.atom == A_TIMEPROP;
}
static Time server_time(void) {
    XEvent e;
    XChangeProperty(d, W, A_TIMEPROP, XA_STRING, 8, PropModeAppend, (unsigned char *)"", 0);
    XIfEvent(d, &e, is_timeprop, NULL);
    return e.xproperty.time;
}

static void own(int sel) {
    Time t = server_time();
    XSetSelectionOwner(d, selatom[sel], W, t);
    owned[sel] = XGetSelectionOwner(d, selatom[sel]) == W;
    owntime[sel] = t;
    logm("%s: %s (%d formatos, %zu bytes)", sname(sel), owned[sel] ? "assumido" : "FALHOU ao assumir",
         cur[sel].n, cur[sel].bytes);
}

static void fetch_reset(void) {
    if (F.incr) free(F.acc.data);
    store_free(&F.got);
    memset(&F, 0, sizeof F);
}

static void fetch_abort(const char *why) {
    if (!F.active) return;
    logm("%s: busca cancelada (%s)", sname(F.sel), why);
    pending[F.sel] = 1;
    fetch_reset();
}

static void fetch_finish(void) {
    int sel = F.sel;
    if (F.got.n > 0) {
        store_free(&cur[sel]);
        cur[sel] = F.got;
        F.got.n = 0; // posse passou para cur
        logm("%s: guardou %d formatos, %zu bytes", sname(sel), cur[sel].n, cur[sel].bytes);
        if (sel == CLIP) own(CLIP);
    } else {
        logm("%s: nada para guardar", sname(sel));
    }
    fetch_reset();
    start_next();
}

static void next_target(void) {
    if (F.first_only && F.got.n > 0) { fetch_finish(); return; }
    while (++F.idx < F.ntargets) {
        request(F.targets[F.idx]);
        return;
    }
    fetch_finish();
}

static void add_item(Atom target, Atom type, int format, unsigned char *data, unsigned long nitems) {
    size_t b = nitems * elsize(format);
    if (F.got.n >= MAX_TARGETS || F.got.bytes + b > MAX_TOTAL) {
        logm("%s: formato descartado (limite)", sname(F.sel));
        free(data);
        return;
    }
    F.got.v[F.got.n++] = (Item){target, type, format, data, nitems};
    F.got.bytes += b;
}

static void fetch_start(int sel) {
    fetch_reset();
    F.active = 1;
    F.sel = sel;
    pending[sel] = 0;
    if (sel == PRI) { // primary: só o texto
        F.stage = 1;
        F.targets[0] = A_UTF8;
        F.targets[1] = XA_STRING;
        F.ntargets = 2;
        F.idx = -1;
        F.first_only = 1;
        next_target();
    } else {
        F.stage = 0;
        request(A_TARGETS);
    }
}

// prioridade para o clipboard
static void start_next(void) {
    if (F.active) return;
    if (pending[CLIP]) fetch_start(CLIP);
    else if (pending[PRI]) fetch_start(PRI);
}

// lê (e apaga) uma propriedade inteira da nossa janela
static int read_prop(Atom prop, Atom *type, int *fmt, unsigned char **data, unsigned long *n) {
    unsigned long after;
    unsigned char *p = NULL;
    if (XGetWindowProperty(d, W, prop, 0, 0x1fffffff, True, AnyPropertyType, type, fmt, n, &after, &p) != Success)
        return 0;
    if (*type == None) {
        if (p) XFree(p);
        return 0;
    }
    size_t b = *n * elsize(*fmt);
    *data = malloc(b ? b : 1);
    if (b) memcpy(*data, p, b);
    XFree(p);
    return 1;
}

// escolhe quais formatos buscar a partir da lista TARGETS do dono
static void pick_targets(const long *list, unsigned long n) {
    Atom atoms[256];
    int na = 0;
    for (unsigned long i = 0; i < n && na < 256; i++) atoms[na++] = (Atom)list[i];
    char *names[256];
    if (!na || !XGetAtomNames(d, atoms, na, names)) return;
    int img = -1, img_png = 0;
    for (int i = 0; i < na; i++) {
        Atom a = atoms[i];
        int skip = a == None || a == A_TARGETS || a == A_TIMESTAMP || a == A_MULTIPLE || a == A_SAVE_TARGETS ||
                   a == A_DELETE || a == A_INSERT_PROPERTY || a == A_INSERT_SELECTION || a == A_LENGTH;
        for (int j = 0; j < F.ntargets && !skip; j++) skip = F.targets[j] == a; // repetido
        if (!skip && (!strncmp(names[i], "image/", 6) || strstr(names[i], "x-qt-image"))) {
            // imagem: um formato só, de preferência PNG
            if (!strcmp(names[i], "image/png")) { img = i; img_png = 1; }
            else if (img < 0 && !img_png && !strncmp(names[i], "image/", 6)) img = i;
            skip = 1;
        }
        if (!skip && F.ntargets < MAX_TARGETS - 1) F.targets[F.ntargets++] = a;
    }
    if (img >= 0) F.targets[F.ntargets++] = atoms[img];
    if (dbg) {
        char buf[2048] = "";
        for (int j = 0; j < F.ntargets; j++) {
            char *nm = XGetAtomName(d, F.targets[j]);
            if (nm && strlen(buf) + strlen(nm) + 2 < sizeof buf) { strcat(buf, nm); strcat(buf, " "); }
            if (nm) XFree(nm);
        }
        logm("clipboard: buscando %d formatos: %s", F.ntargets, buf);
    }
    for (int i = 0; i < na; i++) XFree(names[i]);
}

static void on_selection_notify(XSelectionEvent *e) {
    if (!F.active || e->requestor != W || e->selection != selatom[F.sel]) return;
    Atom want = F.stage == 0 ? A_TARGETS : F.targets[F.idx];
    if (e->target != want || F.incr) return; // resposta atrasada de um pedido antigo
    if (e->property == None) {
        if (F.stage == 0) { // dono sem TARGETS (raro): tenta texto direto
            F.stage = 1;
            F.targets[0] = A_UTF8;
            F.targets[1] = XA_STRING;
            F.ntargets = 2;
            F.first_only = 1;
            F.idx = -1;
        }
        next_target();
        return;
    }
    if (e->property != F.prop) return;
    Atom type;
    int fmt;
    unsigned char *data;
    unsigned long n;
    if (!read_prop(F.prop, &type, &fmt, &data, &n)) { next_target(); return; }
    if (F.stage == 0) {
        if (type == XA_ATOM && fmt == 32) pick_targets((const long *)data, n);
        free(data);
        F.stage = 1;
        F.idx = -1;
        next_target();
    } else if (type == A_INCR) {
        // conteúdo grande: o dono manda em pedaços, um a cada vez que apagamos a propriedade
        // (o read_prop já apagou, então o primeiro pedaço está a caminho)
        free(data);
        F.incr = 1;
        F.acc = (Item){F.targets[F.idx], None, 8, NULL, 0};
        F.deadline = now() + FETCH_IDLE_TIMEOUT;
    } else {
        add_item(F.targets[F.idx], type, fmt, data, n);
        next_target();
    }
}

static void on_own_property(XPropertyEvent *e) {
    if (!F.active || !F.incr || e->atom != F.prop || e->state != PropertyNewValue) return;
    Atom type;
    int fmt;
    unsigned char *data;
    unsigned long n;
    if (!read_prop(F.prop, &type, &fmt, &data, &n)) return;
    F.deadline = now() + FETCH_IDLE_TIMEOUT;
    if (n == 0) { // pedaço vazio = fim
        free(data);
        F.incr = 0;
        if (F.acc.type != None) add_item(F.acc.target, F.acc.type, F.acc.format, F.acc.data, F.acc.nitems);
        else free(F.acc.data);
        F.acc.data = NULL;
        next_target();
        return;
    }
    if (F.acc.type == None) { F.acc.type = type; F.acc.format = fmt; }
    size_t es = elsize(F.acc.format), have = F.acc.nitems * es, add = n * elsize(fmt);
    if (F.got.bytes + have + add > MAX_TOTAL) {
        logm("%s: formato grande demais, descartado", sname(F.sel));
        free(data);
        free(F.acc.data);
        F.acc.data = NULL;
        F.incr = 0;
        next_target();
        return;
    }
    unsigned char *nd = realloc(F.acc.data, have + add);
    if (!nd) { free(data); return; }
    memcpy(nd + have, data, add);
    F.acc.data = nd;
    F.acc.nitems += add / es;
    free(data);
}

// ---- atender quem cola ---------------------------------------------------------------------------
typedef struct {
    int used;
    Window w;
    Atom prop, type;
    int format;
    unsigned char *data; // cópia própria: o conteúdo atual pode ser trocado no meio da transferência
    unsigned long nitems, off;
    double deadline;
} Xfer;
static Xfer X[MAX_XFERS];

static void xfer_end(Xfer *x) {
    free(x->data);
    x->used = 0;
    int other = 0;
    for (int i = 0; i < MAX_XFERS; i++) other |= X[i].used && X[i].w == x->w;
    if (!other) XSelectInput(d, x->w, NoEventMask);
}

static int is_text_target(Atom a) {
    return a == A_UTF8 || a == XA_STRING || a == A_TEXT || a == A_TEXT_PLAIN || a == A_TEXT_PLAIN_UTF8;
}

static void on_selection_request(XSelectionRequestEvent *r) {
    XSelectionEvent ev = {0};
    ev.type = SelectionNotify;
    ev.display = d;
    ev.requestor = r->requestor;
    ev.selection = r->selection;
    ev.target = r->target;
    ev.time = r->time;
    ev.property = None;
    int sel = r->selection == selatom[CLIP] ? CLIP : r->selection == selatom[PRI] ? PRI : -1;
    Atom prop = r->property == None ? r->target : r->property;
    if (sel >= 0 && owned[sel]) {
        Store *s = &cur[sel];
        if (r->target == A_TARGETS) {
            long list[MAX_TARGETS + 2];
            int n = 0;
            list[n++] = A_TARGETS;
            list[n++] = A_TIMESTAMP;
            for (int i = 0; i < s->n; i++) list[n++] = s->v[i].target;
            XChangeProperty(d, r->requestor, prop, XA_ATOM, 32, PropModeReplace, (unsigned char *)list, n);
            ev.property = prop;
        } else if (r->target == A_TIMESTAMP) {
            long t = owntime[sel];
            XChangeProperty(d, r->requestor, prop, XA_INTEGER, 32, PropModeReplace, (unsigned char *)&t, 1);
            ev.property = prop;
        } else {
            Item *it = NULL;
            Atom type = None;
            for (int i = 0; i < s->n && !it; i++)
                if (s->v[i].target == r->target) { it = &s->v[i]; type = it->type; }
            // pediu um nome de texto que o dono não ofereceu: serve o texto que temos
            if (!it && is_text_target(r->target))
                for (int i = 0; i < s->n && !it; i++)
                    if (is_text_target(s->v[i].target) && s->v[i].format == 8) {
                        it = &s->v[i];
                        type = r->target == A_TEXT ? A_UTF8 : r->target; // o tipo da resposta = o pedido
                    }
            if (it) {
                size_t bytes = it->nitems * elsize(it->format);
                if (bytes <= incr_threshold) {
                    XChangeProperty(d, r->requestor, prop, type, it->format, PropModeReplace, it->data, it->nitems);
                    ev.property = prop;
                } else {
                    int k = 0;
                    while (k < MAX_XFERS && X[k].used) k++;
                    unsigned char *copy = k < MAX_XFERS ? malloc(bytes) : NULL;
                    if (copy) {
                        memcpy(copy, it->data, bytes);
                        X[k] = (Xfer){1, r->requestor, prop, type, it->format, copy, it->nitems, 0,
                                      now() + XFER_IDLE_TIMEOUT};
                        // o app que cola apaga a propriedade a cada pedaço lido: isso nos avisa
                        XSelectInput(d, r->requestor, PropertyChangeMask);
                        long total = bytes;
                        XChangeProperty(d, r->requestor, prop, A_INCR, 32, PropModeReplace, (unsigned char *)&total, 1);
                        ev.property = prop;
                        logm("%s: enviando %zu bytes em pedaços", sname(sel), bytes);
                    }
                }
            }
        }
    }
    XSendEvent(d, r->requestor, False, NoEventMask, (XEvent *)&ev);
}

static void on_foreign_property(XPropertyEvent *e) {
    if (e->state != PropertyDelete) return;
    for (int i = 0; i < MAX_XFERS; i++) {
        Xfer *x = &X[i];
        if (!x->used || x->w != e->window || x->prop != e->atom) continue;
        size_t es = elsize(x->format);
        unsigned long n = x->nitems - x->off, max = CHUNK / es;
        if (n > max) n = max;
        XChangeProperty(d, x->w, x->prop, x->type, x->format, PropModeReplace, x->data + x->off * es, n);
        x->off += n;
        x->deadline = now() + XFER_IDLE_TIMEOUT;
        if (n == 0) xfer_end(x); // acabou de mandar o pedaço vazio (fim)
        return;
    }
}

// ---- dono da seleção mudou -----------------------------------------------------------------------
static void on_owner_change(XFixesSelectionNotifyEvent *s) {
    int sel = s->selection == selatom[CLIP] ? CLIP : PRI;
    if (s->owner == W) return; // fomos nós
    if (s->subtype == XFixesSetSelectionOwnerNotify && s->owner != None) {
        owned[sel] = 0;
        if (F.active && (F.sel == sel || sel == CLIP)) fetch_abort("dono novo");
        pending[sel] = 1;
        start_next();
    } else {
        // o dono fechou (ou largou a seleção): assume com o último conteúdo guardado
        if (F.active && F.sel == sel) fetch_abort("dono fechou");
        pending[sel] = 0;
        if (cur[sel].n > 0) own(sel);
        start_next();
    }
}

static void check_timeouts(double t) {
    if (F.active && t >= F.deadline) {
        logm("%s: dono não respondeu em %.0f s", sname(F.sel), FETCH_IDLE_TIMEOUT);
        if (F.stage == 0) {
            fetch_finish(); // nem a lista de formatos veio: desiste desta cópia
        } else {
            if (F.incr) { free(F.acc.data); F.acc.data = NULL; F.incr = 0; }
            next_target();
        }
    }
    for (int i = 0; i < MAX_XFERS; i++)
        if (X[i].used && t >= X[i].deadline) {
            logm("transferência abandonada pelo app que colava");
            xfer_end(&X[i]);
        }
}

static double next_deadline(double t) {
    double nd = t + 60;
    if (F.active && F.deadline < nd) nd = F.deadline;
    for (int i = 0; i < MAX_XFERS; i++)
        if (X[i].used && X[i].deadline < nd) nd = X[i].deadline;
    return nd;
}

int main(void) {
    dbg = getenv("CLIP_KEEPER_DEBUG") && *getenv("CLIP_KEEPER_DEBUG");
    d = XOpenDisplay(NULL);
    if (!d) { fprintf(stderr, "clip-keeperd: sem display\n"); return 1; }
    int fev, ferr;
    if (!XFixesQueryExtension(d, &fev, &ferr)) { fprintf(stderr, "clip-keeperd: sem XFixes\n"); return 1; }
    XSetErrorHandler(xerr);

    Window root = DefaultRootWindow(d);
    W = XCreateSimpleWindow(d, root, -10, -10, 1, 1, 0, 0, 0);
    XStoreName(d, W, "clip-keeperd");
    XSelectInput(d, W, PropertyChangeMask);

    selatom[CLIP] = XInternAtom(d, "CLIPBOARD", False);
    selatom[PRI] = XA_PRIMARY;
    A_TARGETS = XInternAtom(d, "TARGETS", False);
    A_TIMESTAMP = XInternAtom(d, "TIMESTAMP", False);
    A_MULTIPLE = XInternAtom(d, "MULTIPLE", False);
    A_SAVE_TARGETS = XInternAtom(d, "SAVE_TARGETS", False);
    A_DELETE = XInternAtom(d, "DELETE", False);
    A_INSERT_PROPERTY = XInternAtom(d, "INSERT_PROPERTY", False);
    A_INSERT_SELECTION = XInternAtom(d, "INSERT_SELECTION", False);
    A_LENGTH = XInternAtom(d, "LENGTH", False);
    A_INCR = XInternAtom(d, "INCR", False);
    A_UTF8 = XInternAtom(d, "UTF8_STRING", False);
    A_TEXT = XInternAtom(d, "TEXT", False);
    A_TEXT_PLAIN = XInternAtom(d, "text/plain", False);
    A_TEXT_PLAIN_UTF8 = XInternAtom(d, "text/plain;charset=utf-8", False);
    A_TIMEPROP = XInternAtom(d, "CLIP_KEEPER_TIME", False);
    for (int i = 0; i < NPROPS; i++) {
        char nm[32];
        snprintf(nm, sizeof nm, "CLIP_KEEPER_%d", i);
        props[i] = XInternAtom(d, nm, False);
    }

    long maxreq = XExtendedMaxRequestSize(d);
    if (!maxreq) maxreq = XMaxRequestSize(d);
    incr_threshold = (size_t)maxreq * 4 - 1024;
    if (incr_threshold > 256 * 1024) incr_threshold = 256 * 1024;

    unsigned long mask = XFixesSetSelectionOwnerNotifyMask | XFixesSelectionWindowDestroyNotifyMask |
                         XFixesSelectionClientCloseNotifyMask;
    XFixesSelectSelectionInput(d, root, selatom[CLIP], mask);
    XFixesSelectSelectionInput(d, root, selatom[PRI], mask);

    // na partida: guarda o que já está copiado (inclusive de uma instância anterior que vai ser encerrada)
    pending[CLIP] = pending[PRI] = 1;
    start_next();
    logm("no ar");

    int fd = ConnectionNumber(d);
    for (;;) {
        while (XPending(d)) {
            XEvent e;
            XNextEvent(d, &e);
            if (e.type == fev + XFixesSelectionNotify) on_owner_change((XFixesSelectionNotifyEvent *)&e);
            else if (e.type == SelectionRequest) on_selection_request(&e.xselectionrequest);
            else if (e.type == SelectionNotify) on_selection_notify(&e.xselection);
            else if (e.type == SelectionClear) {
                for (int s = 0; s < 2; s++)
                    if (e.xselectionclear.selection == selatom[s]) owned[s] = 0;
            } else if (e.type == PropertyNotify) {
                if (e.xproperty.window == W) on_own_property(&e.xproperty);
                else on_foreign_property(&e.xproperty);
            }
        }
        double t = now();
        check_timeouts(t);
        XFlush(d);
        if (XPending(d)) continue;
        double wait = next_deadline(t) - t;
        if (wait < 0) wait = 0;
        struct timeval tv = {(long)wait, (long)((wait - (long)wait) * 1e6)};
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(fd, &rf);
        if (select(fd + 1, &rf, NULL, NULL, &tv) < 0 && errno != EINTR) return 1;
    }
}
