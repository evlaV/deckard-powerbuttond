// SPDX-License-Identifier: BSD-2-Clause
//
// Copyright (c) 2023-2025 Valve Software
// Maintainer: Vicki Pfau <vi@endrift.com>
#include <errno.h>
#include <fcntl.h>
#include <libevdev/libevdev.h>
#include <libudev.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <systemd/sd-bus.h>

#define MAX_DEVS 10

#define MOD_LSHIFT 0x01
#define MOD_RSHIFT 0x02
#define MOD_SHIFT 0x03
#define MOD_LCTRL 0x04
#define MOD_RCTRL 0x08
#define MOD_CTRL 0x0C
#define MOD_LALT 0x10
#define MOD_RALT 0x20
#define MOD_ALT 0x30
#define MOD_LMETA 0x40
#define MOD_RMETA 0x80
#define MOD_META 0xC0

extern char** environ;
static bool got_alarm = false;
static bool got_hup = false;

struct evdev_context {
	struct libevdev* dev;
	int modifiers;
};

void alarm_handler(int) {
	got_alarm = true;
}

void hup_handler(int) {
	got_hup = true;
}

bool open_dev(const char* path, struct evdev_context* ctx) {
	int fd = open(path, O_RDONLY | O_NONBLOCK);
	if (fd < 0) {
		return false;
	}
	struct libevdev* dev;
	if (libevdev_new_from_fd(fd, &dev) < 0) {
		close(fd);
		return false;
	}
	bool has_meta = libevdev_has_event_code(dev, EV_KEY, KEY_LEFTMETA) && libevdev_has_event_code(dev, EV_KEY, KEY_F16);
	bool has_power = libevdev_has_event_code(dev, EV_KEY, KEY_POWER);
	bool has_lid = libevdev_has_event_code(dev, EV_SW, SW_LID);
	if (!has_meta && !has_power && !has_lid) {
		libevdev_free(dev);
        close(fd);
		return false;
	}
	ctx->dev = dev;
	return true;
}

size_t find_devs(struct evdev_context* devs) {
	struct udev* udev = udev_new();
	size_t num_devs = 0;
	if (!udev) {
		return 0;
	}
	struct udev_enumerate* uenum = udev_enumerate_new(udev);
	if (!uenum) {
		goto out;
	}

	if (udev_enumerate_add_match_subsystem(uenum, "input") < 0) {
		goto out;
	}

	if (udev_enumerate_add_match_sysname(uenum, "event*") < 0) {
		goto out;
	}

	if (udev_enumerate_add_match_property(uenum, "STEAMOS_POWER_BUTTON", "1") < 0) {
		goto out;
	}

	if (udev_enumerate_scan_devices(uenum) < 0) {
		goto out;
	}

	struct udev_list_entry* devices = udev_enumerate_get_list_entry(uenum);

	for (; devices && num_devs < MAX_DEVS; devices = udev_list_entry_get_next(devices)) {
		const char* syspath = udev_list_entry_get_name(devices);
		struct udev_device* dev = udev_device_new_from_syspath(udev, syspath);
		if (!dev) {
			continue;
		}
		if (udev_device_get_property_value(dev, "STEAMOS_POWER_BUTTON_IGNORE")) {
			continue;
		}
		const char* devpath = udev_device_get_devnode(dev);
		if (devpath) {
			if (open_dev(devpath, &devs[num_devs])) {
				printf("Found power button device at %s\n", devpath);
				++num_devs;
			}
		}
		udev_device_unref(dev);
	}
	fflush(stdout);

out:
	if (uenum) {
		udev_enumerate_unref(uenum);
	}
	udev_unref(udev);

	return num_devs;
}

int preparing_for_sleep(void) {
	sd_bus* bus = NULL;
	sd_bus_error err = SD_BUS_ERROR_NULL;
	int r, prep_for_sleep = 0;

	r = sd_bus_open_system(&bus);
	if (r < 0) {
		fprintf(stderr, "dbus open fail: %s\n", strerror(-r));
		return -1;
	}

	r = sd_bus_get_property_trivial(
		bus,
		"org.freedesktop.login1",
		"/org/freedesktop/login1",
		"org.freedesktop.login1.Manager",
		"PreparingForSleep",
		&err,
		'b', &prep_for_sleep);

	if (r < 0) {
		fprintf(stderr, "dbus query fail: %s: %s\n", err.name, err.message);
		sd_bus_error_free(&err);
		sd_bus_unref(bus);
		return -1;
	}

	sd_bus_unref(bus);

	return prep_for_sleep;
}

void steam_message(const char* type) {
	char steam[PATH_MAX];
	char message[32];
	char* home = getenv("HOME");
	char* const args[] = {steam, "-ifrunning", message, NULL};

	alarm(0);
	got_alarm = false;

	if (preparing_for_sleep() == 1) {
		// We want to ignore this event because we either already are suspending, or currently resuming.
		// The pending long-press alarm has already been cancelled above.
		printf("skipping %s since we are already suspending or still actively resuming\n", type);
		fflush(stdout);
		return;
	}

#if defined(__aarch64__)
	snprintf(steam, sizeof(steam), "%s/.steam/binarm64/steam", home);
#else
	snprintf(steam, sizeof(steam), "%s/.steam/bin32/steam", home);
#endif
	snprintf(message, sizeof(message), "steam://%s", type);

	printf("submitting %s to steam\n", type);
	fflush(stdout);

	pid_t pid;
	if (posix_spawn(&pid, steam, NULL, NULL, args, environ) < 0) {
		return;
	}
	while (true) {
		if (waitpid(pid, NULL, 0) > 0) {
			break;
		}
		if (errno != EINTR && errno != EAGAIN) {
			break;
		}
	}
}

void close_devs(struct evdev_context* devs, size_t num_devs) {
	size_t i;
	for (i = 0; i < num_devs; ++i) {
		int fd = libevdev_get_fd(devs[i].dev);
		libevdev_free(devs[i].dev);
		if (fd >= 0) {
			close(fd);
		}
		memset(&devs[i], 0, sizeof(*devs));
	}
}

int main(int argc, char* argv[]) {
	struct sigaction sa = {0};

	sa.sa_handler = alarm_handler;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGALRM, &sa, NULL);

	sa.sa_handler = hup_handler;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGHUP, &sa, NULL);

	struct evdev_context devs[MAX_DEVS] = {0};
	struct pollfd pfds[MAX_DEVS] = {0};
	size_t num_devs = 0;

	if (argc >= 2) {
		int i;
		for (i = 0; i < argc - 1 && num_devs < MAX_DEVS; ++i) {
			if (open_dev(argv[i + 1], &devs[num_devs])) {
				++num_devs;
			}
		}
	} else {
		num_devs = find_devs(devs);
	}
	if (!num_devs) {
		return 0;
	}
	size_t i;
	for (i = 0; i < MAX_DEVS; ++i) {
		pfds[i].events = POLLIN;
	}

	bool press_active = false;
	while (true) {
		if (got_hup) {
			got_hup = false;
			close_devs(devs, num_devs);
			num_devs = find_devs(devs);
			if (!num_devs) {
				break;
			}
		}

		for (i = 0; i < num_devs; ++i) {
			pfds[i].fd = libevdev_get_fd(devs[i].dev);
			pfds[i].revents = 0;
		}

		int res = poll(pfds, num_devs, -1);
		if (res < 0 && errno == EINTR && press_active && got_alarm) {
			press_active = false;
			steam_message("longpowerpress");
		} else if (res <= 0) {
			continue;
		}

		for (i = 0; i < num_devs; ++i) {
			struct evdev_context* ctx = &devs[i];
			if ((pfds[i].revents & (POLLERR | POLLHUP)) == (POLLERR | POLLHUP)) {
				got_hup = true;
				break;
			}
			if (!(pfds[i].revents & POLLIN)) {
				continue;
			}
			struct input_event ev;
			do {
				res = libevdev_next_event(ctx->dev, LIBEVDEV_READ_FLAG_NORMAL, &ev);
				while (res == LIBEVDEV_READ_STATUS_SYNC) {
					res = libevdev_next_event(ctx->dev, LIBEVDEV_READ_FLAG_SYNC, &ev);
				}
				if (res != LIBEVDEV_READ_STATUS_SUCCESS) {
					break;
				}
				if (ev.type == EV_KEY) {
					switch (ev.code) {
					case KEY_POWER:
						if (ev.value == 1) {
							press_active = true;
							alarm(1);
						} else if (ev.value == 0 && press_active) {
							press_active = false;
							steam_message("shortpowerpress");
						}
						break;
					case KEY_LEFTSHIFT:
						ctx->modifiers &= ~MOD_LSHIFT;
						if (ev.value > 0) {
							ctx->modifiers |= MOD_LSHIFT;
						}
						break;
					case KEY_RIGHTSHIFT:
						ctx->modifiers &= ~MOD_RSHIFT;
						if (ev.value > 0) {
							ctx->modifiers |= MOD_RSHIFT;
						}
						break;
					case KEY_LEFTCTRL:
						ctx->modifiers &= ~MOD_LCTRL;
						if (ev.value > 0) {
							ctx->modifiers |= MOD_LCTRL;
						}
						break;
					case KEY_RIGHTCTRL:
						ctx->modifiers &= ~MOD_RCTRL;
						if (ev.value > 0) {
							ctx->modifiers |= MOD_RCTRL;
						}
						break;
					case KEY_LEFTALT:
						ctx->modifiers &= ~MOD_LALT;
						if (ev.value > 0) {
							ctx->modifiers |= MOD_LALT;
						}
						break;
					case KEY_RIGHTALT:
						ctx->modifiers &= ~MOD_RALT;
						if (ev.value > 0) {
							ctx->modifiers |= MOD_RALT;
						}
						break;
					case KEY_LEFTMETA:
						ctx->modifiers &= ~MOD_LMETA;
						if (ev.value > 0) {
							ctx->modifiers |= MOD_LMETA;
						}
						break;
					case KEY_RIGHTMETA:
						ctx->modifiers &= ~MOD_RMETA;
						if (ev.value > 0) {
							ctx->modifiers |= MOD_RMETA;
						}
						break;
					case KEY_F16:
						if (ev.value == 1 && (ctx->modifiers & MOD_META) && !(ctx->modifiers & ~MOD_META)) {
							press_active = false;
							steam_message("longpowerpress");
						}
						break;
					}
				} else if (ev.type == EV_SW) {
					if (ev.code == SW_LID && ev.value == 1) {
						press_active = false;
						steam_message("lidswitch");
					}
				}
			} while (libevdev_has_event_pending(ctx->dev) > 0);
			if (res == -EINTR) {
				if (press_active && got_alarm) {
					press_active = false;
					steam_message("longpowerpress");
				} else if (got_hup) {
					break;
				}
			}
		}
	}

	close_devs(devs, num_devs);
	return 0;
}
