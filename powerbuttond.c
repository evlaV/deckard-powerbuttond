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
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <systemd/sd-bus.h>

#define MAX_DEVS 10
#define BUS_IDX MAX_DEVS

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
	if ((!has_meta && !has_power && !has_lid) || libevdev_set_clock_id(dev, CLOCK_BOOTTIME) < 0) {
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

static uint64_t last_resume_ns; // CLOCK_BOOTTIME of the last PrepareForSleep(false)

uint64_t get_time_ns() {
	struct timespec ts;
	clock_gettime(CLOCK_BOOTTIME, &ts);
	return (uint64_t) ts.tv_sec * 1000000000 + ts.tv_nsec;
}

uint64_t event_time_ns(const struct input_event* ev) {
	return ev->time.tv_sec * 1000000000ULL + ev->time.tv_usec * 1000;
}

// Drain the queue and execute on_prepare_for_sleep if needed
int drain_bus(sd_bus* const bus) {
	int r;
	while ((r = sd_bus_process(bus, NULL)) > 0) {}
	if (r < 0) {
		fprintf(stderr, "dbus process fail: %s\n", strerror(-r));
	}
	return r;
}

int on_prepare_for_sleep(sd_bus_message* m, void*, sd_bus_error*) {
	int is_suspending = 0; // 1 if logind is about to suspend, 0 if resumed
	const int r = sd_bus_message_read(m, "b", &is_suspending);
	if (r < 0) {
		fprintf(stderr, "PrepareForSleep parse failed: %s\n", strerror(-r));
		return 0;
	}
	if (!is_suspending) {
		last_resume_ns = get_time_ns();
	}
	return 0;
}

int preparing_for_sleep(sd_bus* const bus) {
	sd_bus_error err = SD_BUS_ERROR_NULL;
	int r, prep_for_sleep = 0;

	r = sd_bus_get_property_trivial(
		bus,
		"org.freedesktop.login1",
		"/org/freedesktop/login1",
		"org.freedesktop.login1.Manager",
		"PreparingForSleep",
		&err,
		'b', &prep_for_sleep);

	if (r < 0) {
		fprintf(stderr, "dbus query fail: %s\n", err.message ? err.message : strerror(-r));
		sd_bus_error_free(&err);
		return -1;
	}

	return prep_for_sleep;
}

void steam_message(sd_bus* const bus, const uint64_t press_start_ns, const char* type) {
	char steam[PATH_MAX];
	char message[32];
	char* home = getenv("HOME");
	char* const args[] = {steam, "-ifrunning", message, NULL};

	alarm(0);
	got_alarm = false;

	const bool is_suspending = preparing_for_sleep(bus) == 1;
	// Drain the queue to check for resume events.
	// If this fails (e.g. connection lost), skip the press.
	if (drain_bus(bus) < 0) {
		return;
	}
	// The press went down before resume finished (wake press)
	const bool was_resuming = last_resume_ns > press_start_ns;

	if (is_suspending || was_resuming) {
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
	struct pollfd pfds[MAX_DEVS + 1] = {0};
	size_t num_devs = 0;
	// System bus for sleep events
	sd_bus* bus = NULL;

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

	{
		int r = sd_bus_open_system(&bus);
		if (r < 0) {
			fprintf(stderr, "dbus open fail: %s\n", strerror(-r));
			return 1;
		}

		r = sd_bus_match_signal(bus, NULL, "org.freedesktop.login1", "/org/freedesktop/login1",
			"org.freedesktop.login1.Manager", "PrepareForSleep", on_prepare_for_sleep, NULL);
		if (r < 0) {
			fprintf(stderr, "Failed to install match rule: %s\n", strerror(-r));
			return 1;
		}

		pfds[BUS_IDX].fd = sd_bus_get_fd(bus);
	}

	bool press_active = false;
	uint64_t last_press_start_ns = 0;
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
		for (i = num_devs; i < MAX_DEVS; ++i) {
			pfds[i].fd = -1;
		}

		if (drain_bus(bus) < 0) {
			return 1; // restart daemon
		}
		pfds[BUS_IDX].events = sd_bus_get_events(bus);

		int res = poll(pfds, MAX_DEVS + 1, -1);
		if (res < 0 && errno == EINTR && press_active && got_alarm) {
			press_active = false;
			steam_message(bus, last_press_start_ns, "longpowerpress");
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
							last_press_start_ns = event_time_ns(&ev);
							press_active = true;
							alarm(1);
						} else if (ev.value == 0 && press_active) {
							press_active = false;
							steam_message(bus, last_press_start_ns, "shortpowerpress");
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
							steam_message(bus, event_time_ns(&ev), "longpowerpress");
						}
						break;
					}
				} else if (ev.type == EV_SW) {
					if (ev.code == SW_LID && ev.value == 1) {
						press_active = false;
						steam_message(bus, event_time_ns(&ev), "lidswitch");
					}
				}
			} while (libevdev_has_event_pending(ctx->dev) > 0);
			if (res == -EINTR) {
				if (press_active && got_alarm) {
					press_active = false;
					steam_message(bus, last_press_start_ns, "longpowerpress");
				} else if (got_hup) {
					break;
				}
			}
		}
	}

	close_devs(devs, num_devs);
	return 0;
}
