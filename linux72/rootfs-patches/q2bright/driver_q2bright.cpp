// SteamVR driver without a device of its own: the brightness of the Quest 2's screen.
// Steam's slider changes SteamVR's setting steamvr/analogGain, if the headset says that its brightness can be changed.  This driver adds
// that to the headset (device 0) and sets the screen's backlight.  Built freestanding, like the port's headset driver; its libc symbols come from vrserver.
#include <stddef.h>
#include <stdint.h>
#include "openvr_driver.h"
extern "C" {
int strcmp(const char *, const char *);
int vsnprintf(char *, size_t, const char *, __builtin_va_list);
int open(const char *, int, ...);
int close(int);
long write(int, const void *, unsigned long);
struct q2ts { long tv_sec, tv_nsec; };
int nanosleep(const q2ts *, q2ts *);
int pthread_create(unsigned long *, const void *, void *(*)(void *), void *);
void __cxa_pure_virtual() {}
}
using namespace vr;

static const float FULL = 1000;      // backlight level at 100 %, what the screen starts with (the panel driver allows 1200)
static const int LOWEST = 20;        // never dark: the menu has to stay visible to change it back
static IVRDriverLog *g_log; static IVRServerDriverHost *g_host; static IVRProperties *g_props; static IVRSettings *g_set;
static volatile int g_want, g_run;

static void Log(const char *fmt, ...)
{
	char b[200]; __builtin_va_list a; __builtin_va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); __builtin_va_end(a);
	if (g_log) g_log->Log(b);
}
// a change waits for the next picture (up to 40 ms), so it happens here and not in vrserver's main loop
static void *screen(void *)
{
	int now = 0; bool failed = false;
	while (g_run) {
		int w = g_want;
		if (w && w != now) {
			char b[12]; int n = 0; for (int d = 1000; d; d /= 10) if (w >= d || d == 1) b[n++] = '0' + w / d % 10;
			int fd = open("/sys/class/backlight/hollywood-jdi/brightness", 1 /*O_WRONLY*/); long r = fd < 0 ? -1 : write(fd, b, n);
			if (fd >= 0) close(fd);
			if (r < 0 && !failed) Log("q2bright: cannot set the screen's brightness\n");
			failed = r < 0; now = w;
		}
		q2ts t = { 0, 30000000 }; nanosleep(&t, 0);
	}
	return 0;
}
// The two ends of "System Profile" in Steam's Performance tab; without these names the slider is missing.  "Performance" is our automatic one (q2power).
static void profiles()
{
	static const char *const keys[] = { "performanceSteamOSManagerCustomProfile", "powersaveSteamOSManagerCustomProfile" }, *const names[] = { "Balanced", "Powersave" };
	char b[64]; EVRSettingsError e;
	for (int i = 0; i < 2; i++) { b[0] = 0; e = VRSettingsError_None; g_set->GetString(k_pch_SteamVR_Section, keys[i], b, sizeof b, &e); if (strcmp(b, names[i])) g_set->SetString(k_pch_SteamVR_Section, keys[i], names[i], &e); }
	b[0] = 0; e = VRSettingsError_None; g_set->GetString(k_pch_SteamVR_Section, "performanceProfile", b, sizeof b, &e);
	if (strcmp(b, names[0]) && strcmp(b, names[1])) g_set->SetString(k_pch_SteamVR_Section, "performanceProfile", names[0], &e);
}
class Provider : public IServerTrackedDeviceProvider {
	int frames = 0; bool told = false;
	template <class T> bool prop(ETrackedDeviceProperty p, T v, PropertyTypeTag_t tag)
	{
		PropertyWrite_t w = {}; w.prop = p; w.writeType = PropertyWrite_Set; w.pvBuffer = &v; w.unBufferSize = sizeof v; w.unTag = tag;
		return g_props->WritePropertyBatch(g_props->TrackedDeviceToPropertyContainer(k_unTrackedDeviceIndex_Hmd), &w, 1) == TrackedProp_Success;
	}
public:
	EVRInitError Init(IVRDriverContext *c) override
	{
		EVRInitError e = VRInitError_None;
		g_log = (IVRDriverLog *)c->GetGenericInterface(IVRDriverLog_Version, &e); g_host = (IVRServerDriverHost *)c->GetGenericInterface(IVRServerDriverHost_Version, &e);
		g_props = (IVRProperties *)c->GetGenericInterface(IVRProperties_Version, &e); g_set = (IVRSettings *)c->GetGenericInterface(IVRSettings_Version, &e);
		if (!g_host || !g_props || !g_set) return VRInitError_Init_InterfaceNotFound;
		unsigned long th; g_run = 1; pthread_create(&th, 0, screen, 0); profiles();
		return VRInitError_None;
	}
	void Cleanup() override { g_run = 0; q2ts t = { 0, 120000000 }; nanosleep(&t, 0); }
	const char *const *GetInterfaceVersions() override { return k_InterfaceVersions; }
	void RunFrame() override
	{
		if (++frames % 5) return;
		if (!told) {
			told = prop(Prop_DisplayMinAnalogGain_Float, 0.0f, k_unFloatPropertyTag) && prop(Prop_DisplayMaxAnalogGain_Float, 1.0f, k_unFloatPropertyTag)
			    && prop(Prop_DisplayMinUIAnalogGain_Float, 0.2f, k_unFloatPropertyTag) && prop(Prop_DisplaySupportsAnalogGain_Bool, true, k_unBoolPropertyTag);
			if (!told) return;
			Log("q2bright: the headset's brightness can be changed now\n");
		}
		EVRSettingsError e = VRSettingsError_None; float g = g_set->GetFloat(k_pch_SteamVR_Section, "analogGain", &e);
		if (e != VRSettingsError_None || !(g >= 0)) return;
		if (g > 1) { g = 1; g_set->SetFloat(k_pch_SteamVR_Section, "analogGain", 1, &e); }   // SteamVR's default is 1.3
		int w = (int)(g * FULL + 0.5f); g_want = w < LOWEST ? LOWEST : w;
	}
	bool ShouldBlockStandbyMode() override { return false; }
	void EnterStandby() override {}
	void LeaveStandby() override {}
};
static Provider g_provider;
extern "C" __attribute__((visibility("default"))) void *HmdDriverFactory(const char *name, int *err)
{
	if (!strcmp(name, IServerTrackedDeviceProvider_Version)) return &g_provider;
	if (err) *err = VRInitError_Init_InterfaceNotFound;
	return 0;
}
