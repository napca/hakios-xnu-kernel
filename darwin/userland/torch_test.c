/*
 * torch_test: the flashlight as an application reaches it on iOS 26/27 -- AVFlashlight, which talks to
 * cameracaptured's flashlight server (com.apple.coremedia.flashlight) -- for a job list:
 *
 *   torch_test [SECONDS]   says whether there is a flashlight and whether it is available, lights it at
 *                          full level for SECONDS (default 2), at a quarter for as long, then off
 *   torch_test --probe     reads capability, availability and kernel state only;
 *                          never powers on/off, sets a level or opens for writing
 *
 * Each step is said on standard error with what came back. The light itself is the kernel's
 * (boot-arg torch=3, /dev/hakios-torch; components/camera/src/inject_capture.c in cameracaptured).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>

/* rc.jobs stderr is not reliably retained. Use the existing diagnostic-only
 * message-buffer bridge as well; this selector does not control the LED. */
static void
report(const char *format, ...)
{
	static io_connect_t connection;
	char line[256];
	va_list args;
	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	fputs(line, stderr);
	if (!connection) {
		io_service_t service = IOServiceGetMatchingService(0, IOServiceMatching("HakiosGPU"));
		if (service) {
			IOServiceOpen(service, mach_task_self(), 0, &connection);
			IOObjectRelease(service);
		}
	}
	if (connection) IOConnectCallMethod(connection, 99, NULL, 0, line, strlen(line) + 1,
	    NULL, NULL, NULL, NULL);
}

static void
error_text(id error, char *out, size_t size)
{
	CFStringRef text;

	if (error == NULL) {
		snprintf(out, size, "no error");
		return;
	}
	text = (CFStringRef)((id (*)(id, SEL))objc_msgSend)(error, sel_registerName("description"));
	if (text == NULL || !CFStringGetCString(text, out, (CFIndex)size, kCFStringEncodingUTF8)) {
		snprintf(out, size, "an error");
	}
}

static bool
level(id light, float value)
{
	id error = NULL;
	char text[300];
	BOOL done = ((BOOL (*)(id, SEL, float, id *))objc_msgSend)(light, sel_registerName("setFlashlightLevel:withError:"), value, &error);

	error_text(error, text, sizeof(text));
	report("torch_test: level %.2f: %s (%.*s); the flashlight says its level is %.2f\n", value, done ? "set" : "NOT SET", 120,
	    text, ((float (*)(id, SEL))objc_msgSend)(light, sel_registerName("flashlightLevel")));
	return done;
}

static bool
kernel_state(void)
{
	uint32_t value = 0;
	int fd = open("/dev/hakios-torch", O_RDONLY);
	if (fd < 0) {
		report("torch_test: kernel state unavailable (open failed)\n");
		return false;
	}
	ssize_t n = read(fd, &value, sizeof(value));
	close(fd);
	if (n != (ssize_t)sizeof(value) || value > 1000) {
		report("torch_test: kernel state unavailable (invalid read)\n");
		return false;
	}
	report("torch_test: kernel state %u of 1000 (read-only)\n", value);
	return true;
}

/* A separate ordinary client, not a replacement for AVFlashlight. Compare a new
 * remote's initial reply and direct query with AVFlashlight's cached state.
 * Check the private ABI at runtime and never call a power/level selector here. */
static void
remote_probe(void)
{
	Class cls = objc_getClass("FigFlashlightRemote");
	SEL init = sel_registerName("initWithInitialAvailableOut:overheatedOut:levelOut:beamWidthOut:");
	Method method = cls ? class_getInstanceMethod(cls, init) : NULL;
	const char *types[] = { "@", ":", "^B", "^B", "^f", "^f" };
	bool valid = method && method_getNumberOfArguments(method) == 6;
	char type[32];

	if (valid) {
		method_getReturnType(method, type, sizeof(type));
		valid = strcmp(type, "@") == 0;
	}
	for (unsigned i = 0; valid && i < 6; i++) {
		method_getArgumentType(method, i, type, sizeof(type));
		valid = strcmp(type, types[i]) == 0;
	}
	Method available = cls ? class_getInstanceMethod(cls, sel_registerName("isAvailable")) : NULL;
	if (valid && available && method_getNumberOfArguments(available) == 2) {
		method_getReturnType(available, type, sizeof(type));
		valid = strcmp(type, "B") == 0;
		for (unsigned i = 0; valid && i < 2; i++) {
			method_getArgumentType(available, i, type, sizeof(type));
			valid = strcmp(type, types[i]) == 0;
		}
	} else {
		valid = false;
	}
	if (!valid) {
		report("torch_test: remote probe skipped (class or ABI unavailable)\n");
		return;
	}
	BOOL initial_available = 0, overheated = 0;
	float initial_level = -1, beam_width = -1;
	id remote = ((id (*)(Class, SEL))objc_msgSend)(cls, sel_registerName("alloc"));
	remote = ((id (*)(id, SEL, BOOL *, BOOL *, float *, float *))objc_msgSend)(remote, init,
	    &initial_available, &overheated, &initial_level, &beam_width);
	if (remote == NULL) {
		report("torch_test: remote creation failed; no initial service state\n");
		return;
	}
	BOOL queried = ((BOOL (*)(id, SEL))objc_msgSend)(remote, sel_registerName("isAvailable"));
	/* A query's NO can also be a transport error; creation establishes only
	 * that the earlier synchronous creation returned a usable object. */
	report("torch_test: remote created; initial available %u, overheated %u; queried available %u\n",
	    (unsigned)initial_available, (unsigned)overheated, (unsigned)queried);
	/* Keep this diagnostic client until process exit, as with the AV client.
	 * Do not add teardown/power-off calls to the read-only branch. */
}

int
main(int argc, char **argv)
{
	bool probe = argc == 2 && strcmp(argv[1], "--probe") == 0;
	unsigned seconds = probe ? 0 : argc > 1 ? (unsigned)atoi(argv[1]) : 2;
	Class cls;
	id light, error = NULL;
	char text[300];
	BOOL on;

	/* A misspelled diagnostic option must not fall through to the LED test. */
	if (argc > 2 || (argc > 1 && argv[1][0] == '-' && !probe)) {
		report("usage: torch_test [SECONDS | --probe]\n");
		return 1;
	}
	bool kernel_ok = probe ? kernel_state() : true;
	if (dlopen("/System/Library/Frameworks/AVFoundation.framework/AVFoundation", RTLD_NOW) == NULL) {
		report("torch_test: no AVFoundation: %.160s\n", dlerror());
		return 1;
	}
	cls = objc_getClass("AVFlashlight");
	if (cls == NULL) {              /* (iOS 17 on: AVFoundation's capture classes are AVFCapture's) */
		dlopen("/System/Library/PrivateFrameworks/AVFCapture.framework/AVFCapture", RTLD_NOW);
		cls = objc_getClass("AVFlashlight");
	}
	if (cls == NULL) {
		report("torch_test: no AVFlashlight class\n");
		return 1;
	}
	BOOL has = ((BOOL (*)(Class, SEL))objc_msgSend)(cls, sel_registerName("hasFlashlight"));
	report("torch_test: +[AVFlashlight hasFlashlight] %d\n", has);
	/* AVFlashlight may throw if constructed on a device it says has none. */
	if (!has) {
		return 1;
	}
	light = ((id (*)(id, SEL))objc_msgSend)(((id (*)(Class, SEL))objc_msgSend)(cls, sel_registerName("alloc")), sel_registerName("init"));
	if (light == NULL) {
		report("torch_test: no AVFlashlight made\n");
		return 1;
	}
	/* Service replies may be scheduled on the client run loop. A sleeping
	 * main thread alone does not establish receipt of the initial state. */
	if (probe) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 2.0, false);
	else sleep(1);
	report("torch_test: available %d, overheated %d\n",
	    ((BOOL (*)(id, SEL))objc_msgSend)(light, sel_registerName("isAvailable")),
	    ((BOOL (*)(id, SEL))objc_msgSend)(light, sel_registerName("isOverheated")));
	if (probe) {
		remote_probe();
		/* Availability requests above use Apple's ordinary client protocol. No
		 * power/level selectors, device writes or thermal overrides here. */
		report("torch_test: read-only probe complete; no light requested\n");
		return kernel_ok ? 0 : 1;
	}
	on = ((BOOL (*)(id, SEL, id *))objc_msgSend)(light, sel_registerName("turnPowerOnWithError:"), &error);
	error_text(error, text, sizeof(text));
	report("torch_test: power on: %s (%.160s)\n", on ? "yes" : "NO", text);
	if (level(light, 1.0f)) {
		sleep(seconds);
	}
	if (level(light, 0.25f)) {
		sleep(seconds);
	}
	level(light, 0.0f);
	((void (*)(id, SEL))objc_msgSend)(light, sel_registerName("turnPowerOff"));
	report("torch_test: power off\n");
	return 0;
}
