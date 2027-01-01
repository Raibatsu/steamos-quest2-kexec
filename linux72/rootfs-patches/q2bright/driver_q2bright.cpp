// SteamVR driver without a device of its own: the brightness of the Quest 2's screen.
// Steam's slider changes SteamVR's setting steamvr/analogGain, if the headset says that its brightness can be changed.  This driver adds
// that to the headset (device 0) and sets the screen's backlight.  It also gives the headset a play area (floor at 0, 2 x 2 m): without one SteamVR
// here does not mind, but a PC that streams to the headset waits for it until the headset gives up.  And it says that the headset is being worn:
// without a sensor for that, a PC that streams to it goes to standby (10 pictures per second) 5 s after the last large movement.  Built freestanding, like the port's headset driver; its libc symbols come from vrserver.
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
static const uint64_t UNIVERSE = 2;
static const char AREA[] = "{\"jsonid\":\"chaperone_info\",\"version\":5,\"time\":\"Fri Jan 01 00:00:00 2027\",\"universes\":[{\"universeID\":\"2\",\"time\":\"Fri Jan 01 00:00:00 2027\","
	"\"play_area\":[2.0,2.0],\"standing\":{\"translation\":[0.0,0.0,0.0],\"yaw\":0.0},"
	"\"collision_bounds\":[[[-1.0,0.0,-1.0],[-1.0,2.43,-1.0],[-1.0,2.43,1.0],[-1.0,0.0,1.0]],[[-1.0,0.0,1.0],[-1.0,2.43,1.0],[1.0,2.43,1.0],[1.0,0.0,1.0]],"
	"[[1.0,0.0,1.0],[1.0,2.43,1.0],[1.0,2.43,-1.0],[1.0,0.0,-1.0]],[[1.0,0.0,-1.0],[1.0,2.43,-1.0],[-1.0,2.43,-1.0],[-1.0,0.0,-1.0]]]}]}";
static IVRDriverLog *g_log; static IVRServerDriverHost *g_host; static IVRProperties *g_props; static IVRSettings *g_set; static IVRDriverInput *g_input;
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
	int frames = 0; bool told = false; VRInputComponentHandle_t worn = k_ulInvalidInputComponentHandle;
	template <class T> bool prop(ETrackedDeviceProperty p, T v, PropertyTypeTag_t tag) { return put(p, &v, sizeof v, tag); }
	bool put(ETrackedDeviceProperty p, const void *v, uint32_t size, PropertyTypeTag_t tag)
	{
		PropertyWrite_t w = {}; w.prop = p; w.writeType = PropertyWrite_Set; w.pvBuffer = (void *)v; w.unBufferSize = size; w.unTag = tag;
		return g_props->WritePropertyBatch(g_props->TrackedDeviceToPropertyContainer(k_unTrackedDeviceIndex_Hmd), &w, 1) == TrackedProp_Success;
	}
public:
	EVRInitError Init(IVRDriverContext *c) override
	{
		EVRInitError e = VRInitError_None;
		g_log = (IVRDriverLog *)c->GetGenericInterface(IVRDriverLog_Version, &e); g_host = (IVRServerDriverHost *)c->GetGenericInterface(IVRServerDriverHost_Version, &e);
		g_props = (IVRProperties *)c->GetGenericInterface(IVRProperties_Version, &e); g_set = (IVRSettings *)c->GetGenericInterface(IVRSettings_Version, &e);
		g_input = (IVRDriverInput *)c->GetGenericInterface(IVRDriverInput_Version, &e);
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
			    && prop(Prop_DisplayMinUIAnalogGain_Float, 0.2f, k_unFloatPropertyTag) && prop(Prop_DisplaySupportsAnalogGain_Bool, true, k_unBoolPropertyTag)
			    && put(Prop_DriverProvidedChaperoneJson_String, AREA, sizeof AREA, k_unStringPropertyTag) && prop(Prop_CurrentUniverseId_Uint64, UNIVERSE, k_unUint64PropertyTag);
			if (!told) return;
			Log("q2bright: the headset's brightness can be changed now\n");
			// always "worn": when it is not, q2sleep puts the whole headset to sleep
			EVRInputError i = g_input ? g_input->CreateBooleanComponent(g_props->TrackedDeviceToPropertyContainer(k_unTrackedDeviceIndex_Hmd), "/proximity", &worn) : VRInputError_IPCError;
			if (i != VRInputError_None) { worn = k_ulInvalidInputComponentHandle; Log("q2bright: no sensor for wearing the headset (%d)\n", i); }
		}
		if (worn != k_ulInvalidInputComponentHandle && !(frames % 50)) g_input->UpdateBooleanComponent(worn, true, 0);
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
