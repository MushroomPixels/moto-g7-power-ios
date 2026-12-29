/*
 * CoreImage without a usable GPU: return nil instead of crashing (docs/apps.md section 3).
 *
 * -[CIContext initWithOptions:] (20H392) asks for the default Metal device, and
 * when it has none, or the device fails CIMetalDeviceIsSupported (supportsFamily:
 * Apple2 and Apple3; OceanMetal is an Apple1 device), it falls back to OpenGL ES
 * through +[CIContext(Internal) internalGLContextWithOptions:] ->
 * +[CIContext(Internal) internalContextWithEAGLContext:options:]. CIGLIsUsable is
 * a constant YES, and CI::GLContext's constructor creates an EAGLContext (API 3,
 * then 2), never checks it, and CI::GLContext::init calls glDisable through the
 * GLES dispatch table of GetMacroContext. This port has no GLES driver, so that
 * table is all zeros: a call to address 0 (Settings in boot 137, creating an app
 * icon through MobileIcons' shared icon compositor context).
 *
 * The bundle is loaded in exactly the processes that reach this path first:
 * CoreImage's Metal check (CIMetalCopyDefaultDevice -> MTLCreateSystemDefaultDevice)
 * loads it (MetalPluginName), before the GL fallback. So at load, in every
 * process (gated for Metal or not), the guard replaces that class method with
 * one that logs and returns nil: CIContext creation then returns nil, which
 * callers handle as "no context" (nil images) instead of dying. CoreImage has no
 * CPU renderer on iOS 16, so nil is the only safe answer without a GPU it accepts.
 * OCEANMETAL_CIGL=1 leaves CoreImage alone (for a future GLES driver).
 * SPDX-License-Identifier: MIT
 */
#include "runtime.h"
#include "om.h"

IMP class_replaceMethod(Class cls, SEL name, IMP imp, const char *types);

static uint32_t g_ci_refused;

static id
ci_no_gl_context(id self, SEL cmd, id eagl, id options)
{
	(void)self;
	(void)cmd;
	(void)options;
	if (__atomic_fetch_add(&g_ci_refused, 1, __ATOMIC_RELAXED) == 0) {
		om_log(eagl ? "CoreImage: a CIContext on an app's EAGLContext asked for: "
			    : "CoreImage: the OpenGL ES fallback asked for (no Metal device it accepts): ",
		       "no GLES driver on this port, returning nil (would call a null GL function; docs/apps.md)");
	}
	return NULL;
}

void
om_ci_guard_install(void)
{
	const char *e = getenv("OCEANMETAL_CIGL");
	if (e && e[0] == '1') {
		om_log("CoreImage: OCEANMETAL_CIGL=1: ", "its OpenGL ES fallback is left as it is");
		return;
	}
	Class ci = objc_getClass("CIContext");
	if (ci == NULL) {
		return;         /* CoreImage is not loaded in this process: nothing can take the GL path yet */
	}
	Class meta = object_getClass((id)ci);
	IMP old = class_replaceMethod(meta, sel_registerName("internalContextWithEAGLContext:options:"),
				      (IMP)ci_no_gl_context, "@32@0:8@16@24");
	om_log("CoreImage: OpenGL ES fallback replaced by nil (no GLES driver)",
	       old ? "" : "; note: +internalContextWithEAGLContext:options: was not there (added)");
}
