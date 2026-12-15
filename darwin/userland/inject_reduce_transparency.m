/*
 * Opt-in repair/diagnostic for the saved Reduce Transparency switch on iOS 27.
 * The persisted key is EnhancedBackgroundContrastEnabled (integer 0/1). UIKit's
 * UIAccessibilityIsReduceTransparencyEnabled calls _AXSEnhanceBackgroundContrastEnabled.
 * In 24B119 that function first consults AccessibilitySupportOverrides.shared's
 * NSNumber reduceTransparency, then its preference cache. The existing setter
 * posts the standard local accessibility change notification on the main queue.
 *
 * Use that supported-by-the-installed-code override ONLY if the saved setting
 * disagrees with the live API. Do not patch code, force transparency globally,
 * rewrite preferences, alter other accessibility settings, or mask an existing
 * override. Removing this library removes the repair. This is not an FPS claim.
 *
 * A serial main-queue timer notices atomic preference-file replacement and also
 * retries classes loaded after this constructor. No per-frame work or sync IPC
 * to cfprefsd/backboardd. File reads are bounded, mobile-owned and no-follow.
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <dispatch/dispatch.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "reduce_transparency_policy.h"

static const char *const preference_path =
    "/private/var/mobile/Library/Preferences/com.apple.Accessibility.plist";
static dispatch_source_t timer;
static BOOL (*query)(void);
static id owner;
static id applied_number;
static bool owns_override, previous_desired;
static unsigned ticks, log_lines;
static io_connect_t log_connection;
#ifdef HAKIOS_RT_MATERIAL_PROBE
#include "reduce_transparency_probe.h"
static void install_material_probe(void);
static void material_transition(bool valid, bool saved, bool live);
#endif

static void
say(const char *format, ...)
{
#ifdef HAKIOS_RT_MATERIAL_PROBE
	const unsigned limit = 224; /* 12 summaries, at most 96 filters, bridge diagnostics */
	char line[384];
#else
	const unsigned limit = 96;
	char line[224];
#endif
	if (__atomic_fetch_add(&log_lines, 1, __ATOMIC_RELAXED) >= limit) {
		return;
	}
	va_list ap;
	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		write(fd, line, strlen(line));
		close(fd);
	}
	if (log_connection == IO_OBJECT_NULL) {
		io_service_t service = IOServiceGetMatchingService(0, IOServiceMatching("HakiosGPU"));
		if (service != IO_OBJECT_NULL) {
			IOServiceOpen(service, mach_task_self(), 0, &log_connection);
			IOObjectRelease(service);
		}
	}
	if (log_connection != IO_OBJECT_NULL) {
		IOConnectCallMethod(log_connection, 99, NULL, 0, line, strlen(line) + 1, NULL, NULL, NULL, NULL);
	}
}

/* Numeric offsets do not change the Objective-C method's ABI. */
static bool
typed(Method method, const char *expected)
{
	const char *types = method ? method_getTypeEncoding(method) : NULL;
	char compact[64];
	size_t n = 0;
	for (; types && *types && n + 1 < sizeof(compact); ++types) {
		if (*types < '0' || *types > '9') {
			compact[n++] = *types;
		}
	}
	compact[n] = 0;
	return types && !*types && strcmp(compact, expected) == 0;
}

#ifdef HAKIOS_RT_MATERIAL_PROBE
/* Diagnostic-only build: observe stock configuration without changing a flag,
 * recipe, filter, tint or opacity. At most four saved-preference windows
 * examine 32 stock calls each and emit three distinct summaries each.
 * It is not a per-frame layer walk and must not be used as a performance A/B.
 *
 * 24B119 MTMaterialView initializes its layer from the live API. The first
 * physical probe saw live=1 already, so forcing that getter again is unjustified.
 * These records distinguish propagation from recipe/filter selection instead.
 */
static void (*original_material_configure)(id, SEL, id);
static struct rt_probe_budget material_budget;
static NSMutableSet<NSString *> *material_seen;

static int
bool_property(id object, const char *name)
{
	SEL selector = sel_registerName(name);
	if (!object || !typed(class_getInstanceMethod(object_getClass(object), selector), "B@:")) {
		return -1;
	}
	return ((BOOL (*)(id, SEL))objc_msgSend)(object, selector) != NO;
}

static id
object_property(id object, const char *name)
{
	SEL selector = sel_registerName(name);
	return object && typed(class_getInstanceMethod(object_getClass(object), selector), "@@:") ?
	    ((id (*)(id, SEL))objc_msgSend)(object, selector) : nil;
}

static void
material_configure(id self, SEL selector, id interpolator)
{
	original_material_configure(self, selector, interpolator);
	unsigned epoch;
	bool saved, live;
	@synchronized (material_seen) {
		if (!rt_probe_sample(&material_budget)) return;
		epoch = material_budget.epoch;
		saved = material_budget.saved;
		live = material_budget.live;
	}
	@autoreleasepool {
		int reduced = bool_property(self, "isReduceTransparencyEnabled");
		int average = bool_property(interpolator, "isAverageColorEnabled");
		int backdrop = bool_property(interpolator, "isBackdropRequiredFinally");
		id recipe = object_property(self, "recipeName");
		if (![recipe isKindOfClass:[NSString class]]) {
			recipe = @"?";
		}
		NSMutableArray<NSString *> *names = [NSMutableArray array];
		id filters = object_property(self, "filters");
		if ([filters isKindOfClass:[NSArray class]]) {
			NSUInteger count = MIN((NSUInteger)8, [filters count]);
			for (NSUInteger i = 0; i < count; i++) {
				id type = object_property(filters[i], "type");
				[names addObject:[type isKindOfClass:[NSString class]] ? type : @"?"];
			}
		}
		NSString *key = [NSString stringWithFormat:@"%@/%d/%d/%d/%@", recipe, reduced,
		    average, backdrop, [names componentsJoinedByString:@","]];
		unsigned sample;
		@synchronized (material_seen) {
			if (material_budget.epoch != epoch || material_budget.summaries >= 3 ||
			    [material_seen containsObject:key]) {
				return;
			}
			[material_seen addObject:key];
			sample = ++material_budget.summaries;
		}
		/* Bound individual strings so every native serial record keeps its newline. */
		dispatch_async(dispatch_get_main_queue(), ^{
			say("rtmaterial2: %.32s epoch %u sample %u saved %d live %d reduce %d average %d backdrop %d recipe %.96s filters %u\n",
			    getprogname(), epoch, sample, saved, live, reduced, average, backdrop, [recipe UTF8String],
			    (unsigned)names.count);
			[names enumerateObjectsUsingBlock:^(NSString *name, NSUInteger index, BOOL *stop) {
				(void)stop;
				const char *type = [name UTF8String];
				say("rtfilter2: %.32s epoch %u sample %u index %u clipped %d type %.128s\n",
				    getprogname(), epoch, sample, (unsigned)index, strlen(type) > 128, type);
			}];
		});
	}
}

static void
material_transition(bool valid, bool saved, bool live)
{
	if (!material_seen) return;
	@synchronized (material_seen) {
		if (rt_probe_transition(&material_budget, valid, saved, live)) {
			[material_seen removeAllObjects];
		}
	}
}

static void
install_material_probe(void)
{
	if (original_material_configure) {
		return;
	}
	Class cls = NSClassFromString(@"MTMaterialLayer");
	SEL selector = sel_registerName("_configureIfNecessaryWithSettingsInterpolator:");
	Method method = class_getInstanceMethod(cls, selector);
	if (!typed(method, "v@:@")) {
		return;
	}
	material_seen = [NSMutableSet set];
	original_material_configure = (void (*)(id, SEL, id))method_getImplementation(method);
	/* An inherited implementation must not be replaced in its superclass. */
	if (!class_addMethod(cls, selector, (IMP)material_configure, method_getTypeEncoding(method))) {
		original_material_configure = (void (*)(id, SEL, id))
		    method_setImplementation(method, (IMP)material_configure);
	}
	say("rtmaterial: %s stock observer installed (4 windows, 32 calls and 3 summaries each)\n", getprogname());
}
#endif

/* Missing key/file means the stock default (off). Malformed/inaccessible data
 * is UNKNOWN, not off: relinquish only our own override on a read failure. */
static bool
read_setting(bool *enabled)
{
	*enabled = false;
	int fd = open(preference_path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0) {
		return errno == ENOENT;
	}
	struct stat st;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != 501 ||
	    st.st_size <= 0 || st.st_size > 1024 * 1024) {
		close(fd);
		return false;
	}
	NSMutableData *data = [NSMutableData dataWithLength:(NSUInteger)st.st_size];
	size_t used = 0;
	while (used < (size_t)st.st_size) {
		ssize_t n = read(fd, (char *)data.mutableBytes + used, (size_t)st.st_size - used);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			close(fd);
			return false;
		}
		used += (size_t)n;
	}
	char extra;
	ssize_t tail = read(fd, &extra, 1);
	struct stat after;
	bool stable = tail == 0 && fstat(fd, &after) == 0 && after.st_size == st.st_size &&
	    after.st_mtimespec.tv_sec == st.st_mtimespec.tv_sec &&
	    after.st_mtimespec.tv_nsec == st.st_mtimespec.tv_nsec;
	close(fd);
	if (!stable) {
		return false;
	}
	id plist = [NSPropertyListSerialization propertyListWithData:data options:NSPropertyListImmutable format:NULL error:NULL];
	if (![plist isKindOfClass:[NSDictionary class]]) {
		return false;
	}
	id value = plist[@"EnhancedBackgroundContrastEnabled"];
	if (!value) {
		return true;
	}
	if (![value isKindOfClass:[NSNumber class]] || ([value doubleValue] != 0 && [value doubleValue] != 1)) {
		return false;
	}
	*enabled = [value boolValue];
	return true;
}

static void
refresh(void)
{
	@autoreleasepool {
		ticks++;
#ifdef HAKIOS_RT_MATERIAL_PROBE
		install_material_probe();
#endif
		Class cls = NSClassFromString(@"AccessibilitySupportOverrides");
		SEL shared = sel_registerName("shared"), get = sel_registerName("reduceTransparency"),
		    set = sel_registerName("setReduceTransparency:");
		if (!query) {
			query = (BOOL (*)(void))dlsym(RTLD_DEFAULT, "UIAccessibilityIsReduceTransparencyEnabled");
		}
		if (!query || !typed(class_getClassMethod(cls, shared), "@@:") ||
		    !typed(class_getInstanceMethod(cls, get), "@@:") ||
		    !typed(class_getInstanceMethod(cls, set), "v@:@")) {
			if (ticks == 1 || ticks == 15) {
				say("rtbridge: %s API/typed override unavailable; left alone\n", getprogname());
			}
			return;
		}
		id object = ((id (*)(id, SEL))objc_msgSend)(cls, shared);
		if (!object) {
			return;
		}
		id current = ((id (*)(id, SEL))objc_msgSend)(object, get);
		if (owns_override && (!current || owner != object)) {
			owns_override = false;
			owner = nil;
			applied_number = nil;
		}
		bool foreign = current && !(owns_override && owner == object && current == applied_number);
		bool desired = false, valid = read_setting(&desired), live = query() != NO;
#ifdef HAKIOS_RT_MATERIAL_PROBE
		material_transition(valid, desired, live);
#endif
		enum rt_action action = rt_decide(valid, desired, live, owns_override, foreign, previous_desired);
		if (ticks == 1 || ticks == 15 || action != RT_LEAVE) {
			say("rtbridge: %s valid %d saved %d live %d owned %d foreign %d action %d\n",
			    getprogname(), valid, desired, live, owns_override, foreign, action);
		}
		if (foreign) {
			owns_override = false;
			owner = nil;
			applied_number = nil;
			return;
		}
		if (action == RT_APPLY || action == RT_RELEASE) {
			owner = object;
			applied_number = action == RT_APPLY ? @(desired) : nil;
			((void (*)(id, SEL, id))objc_msgSend)(object, set, applied_number);
			owns_override = action == RT_APPLY;
			previous_desired = desired;
			// The built-in setter enqueues its change/notification on this same main queue.
			dispatch_async(dispatch_get_main_queue(), ^{
				say("rtbridge: %s after saved %d live %d override %d\n",
				    getprogname(), desired, query() != NO, owns_override);
			});
		}
	}
}

__attribute__((constructor)) static void
start(void)
{
	/* Only explicit injection opts in. No default image inserts this library. */
	dispatch_async(dispatch_get_main_queue(), ^{
		timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
		if (!timer) {
			return;
		}
		dispatch_source_set_timer(timer, DISPATCH_TIME_NOW, NSEC_PER_SEC, NSEC_PER_SEC / 4);
		dispatch_source_set_event_handler(timer, ^{ refresh(); });
		dispatch_resume(timer);
	});
}
