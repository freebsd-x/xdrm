# Sleep, from start to finish

docs/suspend.md is how xdrm_intel survives S3. This is the rest: what
puts the machine to sleep, what happens around it, and what wakes it
up. Most of it is in the compositor (core/xserver) and xsessiond, not
in the kernel; it lives here because it is the driver's suspend work
that makes it possible.

## Where things stand (2026-12-13)

- The desktop runs on xdrm_intel (xdrm.ko + xdrm_intel.ko loaded), so
  the machine can sleep only once suspend step 5 (the hardware test,
  hwtest/suspend.sh) passes. Suspend needs hw.xdrm_intel.panel_off=1
  today, or the driver refuses it.
- Sleep in the power menu does nothing: PowerService runs
  `acpiconf -s 3`, which needs root, and the compositor runs as the
  user. Hibernate (`-s 4`) the same; S4 isn't dependable on FreeBSD
  anyway, so it should go.
- SetLidPolicy writes hw.acpi.lid_switch_state with sysctl(8): root
  again, so it fails. It should stay NONE (it is): the kernel must not
  sleep on its own when the lid closes, or nothing gets locked first.
- Lid closed (2c4fea6): the screen goes dark and locks; nothing sleeps.
- PowerService keeps a sleep timeout (15 min) that nothing acts on.
- Nothing watches the battery running low.
- hw.acpi.power_button_state is S5: the power button turns the machine
  off at once, with no question and nothing saved.

## Design

**One path to sleep.** Every reason (menu, lid, idle, battery) ends in
the same compositor function, `sleepNow(reason)`:

1. Lock, unless locking is off in Settings or this is the greeter.
2. Wait until the lock screen is on screen (its first frame flipped),
   so waking never shows the desktop for a moment. Give up waiting
   after 2 s and sleep anyway: a stuck lock screen mustn't keep a
   laptop awake in a bag.
3. Pause what would go wrong across S3: audio streams (the mixer stops
   writing; HDA is reset by the kernel), and the GPU queue drains (the
   driver does this itself).
4. Ask xsessiond to suspend.

**xsessiond does the suspend.** A new fixed verb, `suspend`, with no
argument (nothing to validate, nothing to inject). It runs
`acpiconf -s 3`. Only the compositor may ask (the broker's existing
trust), and at most once every few seconds, so a broken client can't
put the machine to sleep over and over. A root daemon verb means the
user reinstalls xsessiond once.

**Waking.** The kernel tells devd "Resume" (/etc/devd.conf already
runs /etc/rc.resume). xsessiond listens on devd's socket, as root
already can, and tells the compositor, which then:
- draws a whole new frame (the driver shows the last one meanwhile);
- counts the wake as input, so the screen doesn't go dark at once;
  unless the lid is still closed, which keeps it dark;
- reads the lid and battery again, and lets audio go on;
- leaves the lock screen up: unlocking is the user's.

A check before building on it: whether the compositor's idle clock
(steady_clock) counts the time asleep. If it does, everything that
counts seconds (dim, lock, dark) fires at once on waking.

**Lid.** With the lid policy at Suspend (the default), closing the
lid goes to sleepNow after it locks; Dark keeps today's behaviour;
Nothing does nothing. Opening the lid wakes the machine through the
firmware (to confirm on this laptop). Once an external monitor works
(docs/external.md), a closed lid with a monitor connected only turns
the panel off, as on other desktops.

**Idle.** After the screen has gone dark, sleep follows after the
sleep timeout: 15 min on battery, never on mains by default. What
holds the screen on already (wake locks, Presentation, an app's Idle
hold: playing video) holds sleep off too. These hold off only idle
sleep: not the menu, not the lid, not the battery.

**Battery.** PowerService already reads hw.acpi.battery.life and
.state. On battery: a notification at 10%, a second one at 5%, and at
3% or ACPI's "critical" state, sleep (S3 keeps going for days on what
is left; hibernate would be the safe answer, but FreeBSD's S4 isn't).
Charging clears the warnings.

**Power button.** Out of scope here, but next to it: S5 should become
NONE (via xsessiond, once), and the compositor shows the power menu
on the button instead (Sleep, Restart, Shut down).

**Headless runs.** Like the lid, the sound card and the backlight
(3eeed64, 961c56f): a headless run never suspends the machine. Its
sleepNow goes to a fake that records the request, which is also how
e2e checks the order (locked, lock screen drawn, then the request).

## Settings

What exists (lid policy, sleep timeout) gets a working back end, plus:
idle sleep on battery and on mains, separately; lock before sleep (on
by default; personal_services.cc already has lock_on_sleep_).

## Testing

- Unit: the sleep policy as a pure function, as idle_policy.h is
  (lid, idle, battery, holds in; sleep or not out).
- e2e (headless, fake suspend): menu Sleep, lid close, idle timeout
  and low battery each give exactly one request, after the lock screen
  is drawn; a wake lock stops only the idle one; the greeter sleeps
  without a lock.
- xsessiond: the verb is refused from anything but the compositor and
  rate-limited (its existing test style).
- Hardware: each way in, with `sysctl hw.acpi` before and after, and
  dmesg for the driver's resume; then a long one (a night in sleep).

## Steps

0. Suspend step 5 passes on this laptop (the hardware test).
1. xsessiond `suspend` verb; sleepNow (lock, wait for it drawn,
   request); the power menu's Sleep uses it; Hibernate removed; the
   headless fake.
2. Waking: devd Resume through xsessiond; redraw, idle, lid, battery.
   The idle clock check.
3. Lid policy Suspend acts; SetLidPolicy stops writing the sysctl.
4. Idle sleep, with holds and the two timeouts.
5. Low battery warnings and sleep.
6. (Later) the power button through the compositor.
