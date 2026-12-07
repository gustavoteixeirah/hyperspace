// selwatch: imprime "clipboard" ou "primary" (uma linha) sempre que o dono dessa seleção muda
// ou fecha. Usado pelo clip-keeper para reagir na hora, sem polling.
// Compilar: gcc -O2 -o selwatch selwatch.c -lX11 -lXfixes
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/extensions/Xfixes.h>
#include <stdio.h>

int main(void) {
    Display *d = XOpenDisplay(NULL);
    if (!d) { fprintf(stderr, "selwatch: sem display\n"); return 1; }
    int ev, err;
    if (!XFixesQueryExtension(d, &ev, &err)) { fprintf(stderr, "selwatch: sem XFixes\n"); return 1; }

    Window root = DefaultRootWindow(d);
    Atom clip = XInternAtom(d, "CLIPBOARD", False);
    unsigned long mask = XFixesSetSelectionOwnerNotifyMask
                       | XFixesSelectionWindowDestroyNotifyMask
                       | XFixesSelectionClientCloseNotifyMask;
    XFixesSelectSelectionInput(d, root, clip, mask);
    XFixesSelectSelectionInput(d, root, XA_PRIMARY, mask);

    for (;;) {
        XEvent e;
        XNextEvent(d, &e);
        if (e.type != ev + XFixesSelectionNotify) continue;
        XFixesSelectionNotifyEvent *s = (XFixesSelectionNotifyEvent *)&e;
        puts(s->selection == clip ? "clipboard" : "primary");
        fflush(stdout);
    }
}
