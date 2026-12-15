/* Exercise the real CoreBrightness client plus the injected bridge. This is
 * not a physical slider test: readback and PMIC diagnostics remain separate
 * from observation of the panel. Run from rc.jobs after the UI has started. */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static void
report(const char *format, ...)
{
	static io_connect_t connection;
	char line[512];
	va_list args;
	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	fputs(line, stderr);
	/* rc.jobs stderr alone is not retained reliably in native oops. */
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

static int
read_value(const char *name)
{
	int level = -1;
	size_t n = sizeof(level);
	if (sysctlbyname(name, &level, &n, NULL, 0)) return -1;
	return level;
}

static void
run_test(void *unused)
{
	(void)unused;
	int original = read_value("hw.backlight.level"), failed = 0;
	int original_auto = read_value("hw.backlight.auto"), manual = 0;
	if (original < 0 || original_auto < 0) { report("brightness_test: missing kernel bridge\n"); exit(1); }
	Class cls = objc_getClass("BrightnessSystemClient");
	SEL setter = sel_registerName("setProperty:forKey:");
	Method method = cls ? class_getInstanceMethod(cls, setter) : NULL;
	if (!method) { report("brightness_test: no client setter\n"); exit(1); }
	const char *type = method_getTypeEncoding(method);
	if (!type || (*type != 'B' && *type != 'c')) {
		report("brightness_test: unsupported setter ABI %s\n", type ? type : "missing");
		exit(1);
	}
	id client = ((id (*)(id, SEL))objc_msgSend)(
	    ((id (*)(Class, SEL))objc_msgSend)(cls, sel_registerName("alloc")), sel_registerName("init"));
	if (!client) { report("brightness_test: client init failed\n"); exit(1); }
	SEL copy = sel_registerName("copyPropertyForKey:");
	if (!class_getInstanceMethod(cls, copy)) { report("brightness_test: no client copy\n"); exit(1); }
	CFTypeRef available = ((CFTypeRef (*)(id, SEL, id))objc_msgSend)(client, copy, (id)CFSTR("CBBrightnessControlAvailable"));
	int control = available && CFGetTypeID(available) == CFBooleanGetTypeID() && CFBooleanGetValue(available);
	if (available) CFRelease(available);
	report("brightness_test: control available %d; power %d cap %d original %d auto %d\n",
	    control, read_value("hw.backlight.power"), read_value("hw.backlight.cap"), original, original_auto);
	if (!control || sysctlbyname("hw.backlight.auto", NULL, NULL, &manual, sizeof(manual))) failed = 1;
	const int levels[] = { 250, 750, original };
	for (unsigned i = 0; i < sizeof(levels) / sizeof(levels[0]); i++) {
		double value = levels[i] / 1000.0;
		CFNumberRef number = CFNumberCreate(NULL, kCFNumberDoubleType, &value);
		if (!number) { failed = 1; break; }
		signed char answer = ((signed char (*)(id, SEL, id, id))objc_msgSend)(client, setter,
		    (id)number, (id)CFSTR("DisplayBrightness"));
		CFRelease(number);
		sleep(3);
		int actual = read_value("hw.backlight.level");
		CFTypeRef result = ((CFTypeRef (*)(id, SEL, id))objc_msgSend)(client, copy, (id)CFSTR("DisplayBrightness"));
		double copied = -1;
		if (result && CFGetTypeID(result) == CFNumberGetTypeID()) CFNumberGetValue(result, kCFNumberDoubleType, &copied);
		if (result) CFRelease(result);
		report("brightness_test: requested %d setter %d kernel %d copied %.3f shown %d raw %d (NOT physical panel proof)\n",
		    levels[i], answer, actual, copied, read_value("hw.backlight.shown"), read_value("hw.backlight.raw"));
		if (!answer || actual != levels[i] || copied < 0) failed = 1;
	}
	/* Restore even if the framework never reached our hook. RAM-only sysctl. */
	if (sysctlbyname("hw.backlight.level", NULL, NULL, &original, sizeof(original))) failed = 1;
	if (sysctlbyname("hw.backlight.auto", NULL, NULL, &original_auto, sizeof(original_auto))) failed = 1;
	report("brightness_test: %s; restore requested level %d auto %d; readback %d auto %d\n",
	    failed ? "FAIL" : "PASS", original, original_auto,
	    read_value("hw.backlight.level"), read_value("hw.backlight.auto"));
	exit(failed);
}

int
main(void)
{
	if (!dlopen("/System/Library/PrivateFrameworks/CoreBrightness.framework/CoreBrightness", RTLD_NOW)) {
		report("brightness_test: CoreBrightness load failed\n");
		return 1;
	}
	/* Loading the framework queues the injected library's late hooks here.
	 * Drain those before the test; a CLI with no main loop never installs them. */
	dispatch_async_f(dispatch_get_main_queue(), NULL, run_test);
	dispatch_main();
}
