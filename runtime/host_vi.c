/* Host stand-ins for nn::vi (display / layers), so the game's display init runs without the
 * console's VI service. Only five entry points are imported by the game; each returns an opaque
 * non-null handle the game just passes around:
 *   Initialize, OpenDefaultDisplay(Display**), CreateLayer(Layer**, Display*),
 *   GetNativeWindow(void**, Layer*), SetLayerScalingMode(Layer*, mode).
 *
 * This is enough to get past nn::vi::CreateLayer. Real presentation comes later through NVN
 * (obtained via nvnBootstrapLoader), which is the graphics milestone. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static void *dummy(void) { static unsigned char pool[64]; static int i; return &pool[(i = (i + 16) & 48)]; }

static uint32_t v_Initialize(void) { return 0; }
static uint32_t v_OpenDefaultDisplay(void **out) { *out = dummy(); return 0; }
static uint32_t v_CreateLayer(void **out, void *display) { (void)display; *out = dummy(); return 0; }
static uint32_t v_GetNativeWindow(void **out, void *layer) { (void)layer; *out = dummy(); return 0; }
static uint32_t v_SetLayerScalingMode(void *layer, int mode) { (void)layer; (void)mode; return 0; }

typedef struct { const char *name; void *fn; } ViEntry;
void *nvi_symbol(const char *name) {
    static const ViEntry t[] = {
        { "_ZN2nn2vi10InitializeEv",                                   (void *)v_Initialize },
        { "_ZN2nn2vi18OpenDefaultDisplayEPPNS0_7DisplayE",             (void *)v_OpenDefaultDisplay },
        { "_ZN2nn2vi11CreateLayerEPPNS0_5LayerEPNS0_7DisplayE",        (void *)v_CreateLayer },
        { "_ZN2nn2vi15GetNativeWindowEPPvPNS0_5LayerE",                (void *)v_GetNativeWindow },
        { "_ZN2nn2vi19SetLayerScalingModeEPNS0_5LayerENS0_11ScalingModeE", (void *)v_SetLayerScalingMode },
    };
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++)
        if (!strcmp(name, t[i].name)) return t[i].fn;
    return NULL;
}
