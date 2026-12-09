/* Host stand-ins for nn::hid (controllers), so the game's input layer runs without the
 * console's hid service. Provenance: repo_backup/NSD3Recomp/src/nn/hid/hid.cpp.
 *
 * No controller is connected: GetNpadStates returns 0 states, GetNpadStyleSet returns the
 * empty set. BindNpadStyleSetUpdateEvent still has to initialize the event it is handed
 * (signalled), because the game waits on it to look at input; with no controller it simply
 * never changes afterwards. The event is the SDK's, so we call nn::os::InitializeEvent. */
#include <stdint.h>
#include <string.h>

extern void *runtime_symbol(const char *name);

typedef void (*InitEventFn)(void *event, int signaled, int mode);

static InitEventFn os_initialize_event(void) {
    static InitEventFn fn;
    static int tried;
    if (!tried) { tried = 1; fn = (InitEventFn)runtime_symbol("_ZN2nn2os15InitializeEventEPNS0_9EventTypeEbNS0_14EventClearModeE"); }
    return fn;
}

static void h_InitializeNpad(void) {}
static void h_SetSupportedNpadIdType(const void *ids, unsigned long n) { (void)ids; (void)n; }
static void h_SetSupportedNpadStyleSet(uint32_t set) { (void)set; }
static void h_SetNpadJoyHoldType(int type) { (void)type; }
static int  h_GetNpadStyleSet(const void *id) { (void)id; return 0; }   /* empty set: nothing connected */

/* BindNpadStyleSetUpdateEvent(const NpadIdType& id, SystemEventType* event, EventClearMode mode).
 * SystemEventType's first member is the EventType, so the event pointer is also the EventType*. */
static void h_BindNpadStyleSetUpdateEvent(const void *id, void *event, int mode) {
    (void)id;
    InitEventFn f = os_initialize_event();
    if (f) f(event, 1, mode);   /* signalled, so the game looks once at start-up */
}

/* GetNpadStates(State* out, int count, const NpadIdType& id) -> states written (0). */
static int  h_GetNpadStates(void *out, int count, const void *id) { (void)out; (void)count; (void)id; return 0; }

static int  h_GetSixAxisSensorHandles(void *h, int n, const void *id, uint32_t set) { (void)h; (void)n; (void)id; (void)set; return 0; }
static void h_StartSixAxisSensor(const void *h) { (void)h; }
static void h_StopSixAxisSensor(const void *h) { (void)h; }
static int  h_GetSixAxisSensorStates(void *s, int n, const void *h) { (void)s; (void)n; (void)h; return 0; }
static int  h_GetVibrationDeviceHandles(void *h, int n, const void *id, uint32_t set) { (void)h; (void)n; (void)id; (void)set; return 0; }
static void h_InitializeVibrationDevice(const void *h) { (void)h; }
static void h_GetVibrationDeviceInfo(void *info, const void *h) { (void)info; (void)h; }
static void h_SendVibrationValue(const void *h, const void *v) { (void)h; (void)v; }
static uint32_t h_ShowControllerSupport(const void *arg) { (void)arg; return 0; }   /* success */
static void h_ShowControllerStrapGuide(void) {}

typedef struct { const char *name; void *fn; } HidEntry;
void *nhid_symbol(const char *name) {
    static const HidEntry t[] = {
        { "_ZN2nn3hid14InitializeNpadEv", (void *)h_InitializeNpad },
        { "_ZN2nn3hid22SetSupportedNpadIdTypeEPKjm", (void *)h_SetSupportedNpadIdType },
        { "_ZN2nn3hid24SetSupportedNpadStyleSetENS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", (void *)h_SetSupportedNpadStyleSet },
        { "_ZN2nn3hid18SetNpadJoyHoldTypeENS0_15NpadJoyHoldTypeE", (void *)h_SetNpadJoyHoldType },
        { "_ZN2nn3hid15GetNpadStyleSetERKj", (void *)h_GetNpadStyleSet },
        { "_ZN2nn3hid27BindNpadStyleSetUpdateEventERKjPNS0_15SystemEventTypeENS3_14EventClearModeE", (void *)h_BindNpadStyleSetUpdateEvent },
        { "_ZN2nn3hid13GetNpadStatesEPNS0_16NpadFullKeyStateEiRKj", (void *)h_GetNpadStates },
        { "_ZN2nn3hid13GetNpadStatesEPNS0_17NpadHandheldStateEiRKj", (void *)h_GetNpadStates },
        { "_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyDualStateEiRKj", (void *)h_GetNpadStates },
        { "_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyLeftStateEiRKj", (void *)h_GetNpadStates },
        { "_ZN2nn3hid13GetNpadStatesEPNS0_17NpadJoyRightStateEiRKj", (void *)h_GetNpadStates },
        { "_ZN2nn3hid23GetSixAxisSensorHandlesEPNS0_19SixAxisSensorHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", (void *)h_GetSixAxisSensorHandles },
        { "_ZN2nn3hid18StartSixAxisSensorERKNS0_19SixAxisSensorHandleE", (void *)h_StartSixAxisSensor },
        { "_ZN2nn3hid17StopSixAxisSensorERKNS0_19SixAxisSensorHandleE", (void *)h_StopSixAxisSensor },
        { "_ZN2nn3hid22GetSixAxisSensorStatesEPNS0_18SixAxisSensorStateEiRKNS0_19SixAxisSensorHandleE", (void *)h_GetSixAxisSensorStates },
        { "_ZN2nn3hid25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", (void *)h_GetVibrationDeviceHandles },
        { "_ZN2nn3hid25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE", (void *)h_InitializeVibrationDevice },
        { "_ZN2nn3hid22GetVibrationDeviceInfoEPNS0_19VibrationDeviceInfoERKNS0_21VibrationDeviceHandleE", (void *)h_GetVibrationDeviceInfo },
        { "_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", (void *)h_SendVibrationValue },
        { "_ZN2nn3hid21ShowControllerSupportERKNS0_20ControllerSupportArgE", (void *)h_ShowControllerSupport },
        { "_ZN2nn3hid24ShowControllerStrapGuideEv", (void *)h_ShowControllerStrapGuide },
    };
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) if (!strcmp(name, t[i].name)) return t[i].fn;
    return NULL;
}
