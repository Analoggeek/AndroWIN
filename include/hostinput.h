#ifndef VMMON_HOSTINPUT_H
#define VMMON_HOSTINPUT_H

/*
 * hostinput.h - host keyboard events for the emulated keyboards.
 *
 * Two keyboards exist for two different reasons and both want the same host
 * keypress:
 *
 *   the i8042 PS/2 controller  - what firmware boot menus read, and what a
 *                                guest without a virtio driver uses
 *   the virtio input device    - what a guest with a virtio driver uses
 *
 * So the host side has no opinion about which guest is listening: it converts
 * an event once and hands it to both. A boot menu ignores the virtio keyboard
 * because it has not loaded a driver for it yet; a guest that has one ignores
 * the PS/2 controller because it never programmed it.
 *
 * SDL2 is optional. Without it the module compiles to nothing and `--keys`
 * remains the only typist, which is what the test harness uses anyway: a VMM
 * in CI has no window server. Building with SDL2 turns on a window that
 * forwards keys and closes on quit.
 */

struct vm;

/*
 * Start reading host keyboard events.
 *
 * Returns 0 when the host input is running, 1 when this build has no SDL2 (not
 * an error -- the caller carries on), and -1 on a real failure. With SDL2 the
 * window is created lazily by `vm_hostinput_pump`, so no window appears until
 * the guest is actually running.
 */
int vm_hostinput_start(struct vm *vm, int enable_window);

/* 1 if this build can accept host keys at all. */
int vm_hostinput_available(void);

/*
 * Drain pending host events and feed them to the keyboards.
 *
 * Called from the run loop between KVM_RUN calls. Without SDL2 this is a no-op,
 * which is why it is safe to call unconditionally.
 */
void vm_hostinput_pump(struct vm *vm);

void vm_hostinput_stop(struct vm *vm);

#endif /* VMMON_HOSTINPUT_H */
