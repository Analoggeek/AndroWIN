/*
 * hostinput.c - host keyboard into both emulated keyboards.
 *
 * Two build modes, one file:
 *
 *   with SDL2     a window opens after the guest starts, keys are read with
 *                 SDL's event queue and translated to scan code set 1
 *   without SDL2  every entry point is a stub. The test harness types with
 *                 `--keys`; a headless CI host has no window server and must
 *                 still be able to build and run the VMM.
 *
 * The SDL2 dependency is detected at compile time (HAVE_SDL2 from the
 * Makefile), not dlopen'd at run time. A VMM that silently changed behaviour
 * depending on whether a library happened to be present is a VMM whose
 * keyboard bugs are unreproducible.
 */
#include <string.h>

#include "hostinput.h"
#include "i8042.h"
#include "log.h"
#include "virtio_input.h"
#include "vm.h"

#ifdef HAVE_SDL2
#include <SDL2/SDL.h>
#endif

#define MAX_KEY_DEVICES 4

/*
 * The keys that matter for a boot menu. Everything else falls through to a
 * dead key, which is deliberate: guessing a mapping for a key the firmware has
 * no use for turns a typo into an unexplained menu selection.
 */
#ifdef HAVE_SDL2
struct sym_key {
	SDL_Keycode sym;
	const char *name;       /* name in the i8042 set-1 table */
};

static const struct sym_key symtable[] = {
	{ SDLK_UP,       "Up" },
	{ SDLK_DOWN,     "Down" },
	{ SDLK_LEFT,     "Left" },
	{ SDLK_RIGHT,    "Right" },
	{ SDLK_RETURN,   "Return" },
	{ SDLK_KP_ENTER, "KP_Enter" },
	{ SDLK_ESCAPE,   "Escape" },
	{ SDLK_HOME,     "Home" },
	{ SDLK_END,      "End" },
	{ SDLK_PAGEUP,   "Page_Up" },
	{ SDLK_PAGEDOWN, "Page_Down" },
	{ SDLK_INSERT,   "Insert" },
	{ SDLK_DELETE,   "Delete" },
	{ SDLK_BACKSPACE,"BackSpace" },
	{ SDLK_TAB,      "Tab" },
	{ SDLK_SPACE,    "space" },
	{ SDLK_F1, "F1" }, { SDLK_F2, "F2" }, { SDLK_F3, "F3" },
	{ SDLK_F4, "F4" }, { SDLK_F5, "F5" }, { SDLK_F6, "F6" },
	{ SDLK_F7, "F7" }, { SDLK_F8, "F8" }, { SDLK_F9, "F9" },
	{ SDLK_F10, "F10" }, { SDLK_F11, "F11" }, { SDLK_F12, "F12" },
};
#endif

struct hostinput_state {
	struct vm *vm;
	int running;
	int want_window;
	int window_open;
	/*
	 * Which keyboards to feed. Resolved once at start from the VM's device
	 * list, so the pump does not walk the list per keypress.
	 */
	struct i8042_dev *kb[MAX_KEY_DEVICES];
	int nkb;
	struct virtio_input *virt[MAX_KEY_DEVICES];
	int nvirt;
#ifdef HAVE_SDL2
	SDL_Window *win;
	SDL_Renderer *ren;
#endif
};

static struct hostinput_state g_hi;

int vm_hostinput_available(void)
{
#ifdef HAVE_SDL2
	return 1;
#else
	return 0;
#endif
}

/*
 * Resolve the device instances once. The run loop owns the device list and
 * passes devices as opaque `void *`, so this is the only place that has to know
 * that a device named "i8042-0x60" carries a struct i8042_dev.
 */
static void resolve_devices(struct hostinput_state *st, struct vm *vm)
{
	int i;

	st->nkb = 0;
	st->nvirt = 0;
	for (i = 0; i < vm->ndevs; i++) {
		const struct device_ops *ops = vm->devs[i];

		if (ops == NULL)
			continue;
		if (strcmp(ops->name, "i8042-0x60") == 0 &&
		    st->nkb < MAX_KEY_DEVICES)
			st->kb[st->nkb++] = vm->dev_data[i];
		else if (strcmp(ops->name, "virtio-input") == 0 &&
			 st->nvirt < MAX_KEY_DEVICES)
			st->virt[st->nvirt++] = vm->dev_data[i];
	}
}

int vm_hostinput_start(struct vm *vm, int enable_window)
{
	memset(&g_hi, 0, sizeof(g_hi));
	g_hi.vm = vm;
	g_hi.want_window = enable_window;
	resolve_devices(&g_hi, vm);
	if (!vm_hostinput_available()) {
		/*
		 * Not a failure. A headless VMM is the normal case for the
		 * test suite; `--keys` is the typist there.
		 */
		log_debug("hostinput: built without SDL2, host keys disabled "
			  "(use --keys)");
		return 1;
	}
	g_hi.running = 1;
	return 0;
}

void vm_hostinput_stop(struct vm *vm)
{
	(void)vm;
#ifdef HAVE_SDL2
	if (g_hi.win != NULL) {
		if (g_hi.ren != NULL)
			SDL_DestroyRenderer(g_hi.ren);
		SDL_DestroyWindow(g_hi.win);
		g_hi.win = NULL;
		g_hi.ren = NULL;
		SDL_QuitSubSystem(SDL_INIT_VIDEO);
		log_debug("hostinput: window closed");
	}
#endif
	g_hi.running = 0;
	g_hi.window_open = 0;
}

/*
 * Send one named key to every listening keyboard.
 *
 * Only SDL calls this today; `--keys` goes through i8042_scancode_for and
 * virtio_input_feed directly because it is not a device-less code path, it is
 * main.c's scripted typist. Kept non-static with the SDL2 guard so the
 * no-SDL2 build has no unused function.
 */
#ifdef HAVE_SDL2
static void deliver_named(const char *name)
{
	uint8_t sc[2];
	int n, i;

	n = i8042_scancode_for(name, sc);
	if (n > 0) {
		for (i = 0; i < g_hi.nkb; i++)
			i8042_queue_type(g_hi.kb[i], sc, n);
	}
	/*
	 * The virtio keyboard takes characters, not key names. Only the
	 * printable ones can be forwarded; an arrow key has no virtio
	 * equivalent in this device's single-character feed, and pretending
	 * otherwise would type a stray letter into a guest.
	 */
	if (name[1] == '\0') {
		char c = name[0];

		for (i = 0; i < g_hi.nvirt; i++)
			(void)virtio_input_feed(g_hi.virt[i], c);
	}
}
#endif /* HAVE_SDL2 */

#ifdef HAVE_SDL2
static void ensure_window(void)
{
	if (g_hi.window_open || !g_hi.want_window)
		return;
	if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
		log_warn("hostinput: SDL video init failed: %s", SDL_GetError());
		g_hi.want_window = 0;
		return;
	}
	g_hi.win = SDL_CreateWindow("vmmon - guest display",
				    SDL_WINDOWPOS_UNDEFINED,
				    SDL_WINDOWPOS_UNDEFINED,
				    640, 480, SDL_WINDOW_SHOWN);
	if (g_hi.win == NULL) {
		log_warn("hostinput: window: %s", SDL_GetError());
		SDL_QuitSubSystem(SDL_INIT_VIDEO);
		g_hi.want_window = 0;
		return;
	}
	g_hi.window_open = 1;
	log_info("hostinput: window open -- arrows and Enter go to the guest, "
		 "close the window to quit");
}

static const char *name_for_sym(SDL_Keycode sym)
{
	size_t i;

	for (i = 0; i < sizeof(symtable) / sizeof(symtable[0]); i++)
		if (symtable[i].sym == sym)
			return symtable[i].name;
	return NULL;
}
#endif

void vm_hostinput_pump(struct vm *vm)
{
	(void)vm;
	if (!g_hi.running)
		return;
#ifdef HAVE_SDL2
	SDL_Event ev;

	ensure_window();
	if (!g_hi.window_open)
		return;
	while (SDL_PollEvent(&ev)) {
		switch (ev.type) {
		case SDL_QUIT:
			log_info("hostinput: window closed by the user");
			g_hi.running = 0;
			return;
		case SDL_KEYDOWN: {
			const char *name;

			/*
			 * Only the initial press. SDL sends repeats while a key
			 * is held, and forwarding those makes the boot menu
			 * scroll at the host key-repeat rate rather than one
			 * entry per press.
			 */
			if (ev.key.repeat)
				break;
			name = name_for_sym(ev.key.keysym.sym);
			if (name != NULL) {
				deliver_named(name);
				break;
			}
			/* A printable key: build a one-character name so the
			 * same table lookup handles it. */
			if (ev.key.keysym.sym >= 0x20 && ev.key.keysym.sym < 0x7F) {
				char one[2];

				one[0] = (char)ev.key.keysym.sym;
				one[1] = '\0';
				deliver_named(one);
			}
			break;
		}
		default:
			break;
		}
	}
#endif
}
