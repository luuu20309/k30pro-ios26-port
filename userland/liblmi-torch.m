/*
 * liblmi-torch.dylib -- SpringBoard AVFlashlight bridge to /dev/lmi-torch
 *
 * On Redmi K30 Pro (lmi) running iOS 26 without an Apple ISP/camera stack,
 * Control Center and Lock Screen flashlight controls go through
 * SBUIFlashlightController -> AVFlashlight (AVFCapture.framework).
 * Without a real FigFlashlight backend, -[AVFlashlight init] returns nil or
 * reports isAvailable=NO.
 *
 * This library hooks AVFlashlight (both at load time and via dyld add-image
 * callback if AVFCapture is loaded lazily) so that:
 *   - +hasFlashlight -> YES
 *   - -init          -> returns a valid AVFlashlight without FigFlashlight
 *   - -isAvailable   -> YES, -isOverheated -> NO
 *   - -flashlightLevel / -setFlashlightLevel:withError: /
 *     -turnPowerOnWithError: / -turnPowerOff
 *     write uint32_t level (0..1000) directly to /dev/lmi-torch (PM8150L).
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <mach-o/dyld.h>
#import <sys/sysctl.h>
#import <fcntl.h>
#import <unistd.h>
#import <pthread.h>
#import <string.h>
#import <stdio.h>

static pthread_mutex_t g_torch_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_torch_fd = -1;
static float g_torch_level = 0.0f;
static BOOL g_hooked_avflashlight = NO;

static void
lmi_say(const char *fmt, ...)
{
	char buf[220];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	sysctlbyname("kern.annibale.say", NULL, NULL, buf, strlen(buf) + 1);
}

static BOOL
lmi_write_torch_level(float level)
{
	if (level < 0.0f) level = 0.0f;
	if (level > 1.0f) level = 1.0f;
	uint32_t val = (uint32_t)(level * 1000.0f + 0.5f);
	if (val > 1000) val = 1000;

	pthread_mutex_lock(&g_torch_lock);
	if (g_torch_fd < 0) {
		g_torch_fd = open("/dev/lmi-torch", O_RDWR);
		if (g_torch_fd < 0) {
			g_torch_fd = open("/dev/redwood-torch", O_RDWR);
		}
	}
	BOOL ok = NO;
	if (g_torch_fd >= 0) {
		ssize_t n = write(g_torch_fd, &val, sizeof(val));
		if (n == (ssize_t)sizeof(val)) {
			ok = YES;
		} else {
			close(g_torch_fd);
			g_torch_fd = -1;
		}
	}
	if (!ok) {
		int ival = (int)val;
		if (sysctlbyname("kern.lmi.torch", NULL, NULL, &ival, sizeof(ival)) == 0) {
			ok = YES;
		}
	}
	if (ok) {
		g_torch_level = level;
	}
	pthread_mutex_unlock(&g_torch_lock);
	lmi_say("lmi-torch: set level=%.2f (val=%u) ok=%d", (double)level, val, ok ? 1 : 0);
	return ok;
}

static BOOL
hook_hasFlashlight(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return YES;
}

static id
hook_init(id self, SEL _cmd)
{
	(void)_cmd;
	struct objc_super sup = {
		.receiver = self,
		.super_class = class_getSuperclass(object_getClass(self)),
	};
	id obj = ((id (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, @selector(init));
	if (obj != nil) {
		lmi_say("lmi-torch: AVFlashlight init -> %p", obj);
	}
	return obj;
}

static void
hook_dealloc(id self, SEL _cmd)
{
	(void)_cmd;
	struct objc_super sup = {
		.receiver = self,
		.super_class = class_getSuperclass(object_getClass(self)),
	};
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, @selector(dealloc));
}

static BOOL
hook_isAvailable(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return YES;
}

static BOOL
hook_isOverheated(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return NO;
}

static float
hook_flashlightLevel(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	pthread_mutex_lock(&g_torch_lock);
	float lv = g_torch_level;
	pthread_mutex_unlock(&g_torch_lock);
	return lv;
}

static BOOL
hook_turnPowerOnWithError(id self, SEL _cmd, NSError **outError)
{
	(void)_cmd;
	(void)outError;
	float target = g_torch_level > 0.0f ? g_torch_level : 1.0f;
	[self willChangeValueForKey:@"flashlightLevel"];
	BOOL ok = lmi_write_torch_level(target);
	[self didChangeValueForKey:@"flashlightLevel"];
	return ok;
}

static void
hook_turnPowerOff(id self, SEL _cmd)
{
	(void)_cmd;
	[self willChangeValueForKey:@"flashlightLevel"];
	(void)lmi_write_torch_level(0.0f);
	[self didChangeValueForKey:@"flashlightLevel"];
}

static BOOL
hook_setFlashlightLevel(id self, SEL _cmd, float level, NSError **outError)
{
	(void)_cmd;
	(void)outError;
	[self willChangeValueForKey:@"flashlightLevel"];
	BOOL ok = lmi_write_torch_level(level);
	[self didChangeValueForKey:@"flashlightLevel"];
	return ok;
}

static BOOL
hook_setFlashlightLevelWithBeamWidth(id self, SEL _cmd, float level, float beamWidth, NSError **outError)
{
	(void)_cmd;
	(void)beamWidth;
	(void)outError;
	[self willChangeValueForKey:@"flashlightLevel"];
	BOOL ok = lmi_write_torch_level(level);
	[self didChangeValueForKey:@"flashlightLevel"];
	return ok;
}

static void
replace_or_add(Class cls, SEL sel, IMP imp, const char *types)
{
	Method m = class_getInstanceMethod(cls, sel);
	if (m != NULL) {
		method_setImplementation(m, imp);
	} else {
		class_addMethod(cls, sel, imp, types);
	}
}

static void
install_avflashlight_hooks(void)
{
	pthread_mutex_lock(&g_torch_lock);
	if (g_hooked_avflashlight) {
		pthread_mutex_unlock(&g_torch_lock);
		return;
	}
	Class cls = objc_getClass("AVFlashlight");
	if (cls == Nil) {
		pthread_mutex_unlock(&g_torch_lock);
		return;
	}
	g_hooked_avflashlight = YES;
	pthread_mutex_unlock(&g_torch_lock);

	Class meta = object_getClass((id)cls);
	replace_or_add(meta, @selector(hasFlashlight), (IMP)hook_hasFlashlight, "B@:");
	replace_or_add(cls, @selector(init), (IMP)hook_init, "@@:");
	replace_or_add(cls, @selector(dealloc), (IMP)hook_dealloc, "v@:");
	replace_or_add(cls, @selector(isAvailable), (IMP)hook_isAvailable, "B@:");
	replace_or_add(cls, @selector(isOverheated), (IMP)hook_isOverheated, "B@:");
	replace_or_add(cls, @selector(flashlightLevel), (IMP)hook_flashlightLevel, "f@:");
	replace_or_add(cls, @selector(turnPowerOnWithError:), (IMP)hook_turnPowerOnWithError, "B@:^@");
	replace_or_add(cls, @selector(turnPowerOff), (IMP)hook_turnPowerOff, "v@:");
	replace_or_add(cls, @selector(setFlashlightLevel:withError:), (IMP)hook_setFlashlightLevel, "B@:f^@");
	replace_or_add(cls, sel_registerName("setFlashlightLevel:beamWidth:withError:"),
	    (IMP)hook_setFlashlightLevelWithBeamWidth, "B@:ff^@");

	lmi_say("lmi-torch: hooked AVFlashlight (%p) in pid=%d", cls, getpid());
}

static void
on_image_added(const struct mach_header *mh, intptr_t slide)
{
	(void)mh;
	(void)slide;
	if (!g_hooked_avflashlight) {
		install_avflashlight_hooks();
	}
}

__attribute__((constructor))
static void
lmi_torch_dylib_init(void)
{
	lmi_say("lmi-torch: loaded in pid=%d", getpid());
	install_avflashlight_hooks();
	if (!g_hooked_avflashlight) {
		_dyld_register_func_for_add_image(on_image_added);
	}
}
