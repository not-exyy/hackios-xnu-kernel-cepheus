/* The four doubles of UIRectCornerRadii are returned in d0..d3 on arm64. */
#include <math.h>

struct cepheus_zoom_radii {
	double a, b, c, d;
};

/* Use the home branch's calculation before the reset as well. This keeps
 * the corner radius continuous when SpringBoard's timer fires. */
static struct cepheus_zoom_radii
cepheus_close_shape(struct cepheus_zoom_radii stock, double icon_scale, double layout_scale, double icon_radius)
{
	if (!isfinite(stock.a) || stock.a <= 0 || stock.a != stock.b || stock.a != stock.c || stock.a != stock.d ||
	    !isfinite(icon_scale) || icon_scale <= 0 || !isfinite(layout_scale) || layout_scale <= 0 ||
	    !isfinite(icon_radius) || icon_radius <= 0) {
		return stock;
	}
	double r = (icon_radius / layout_scale) * icon_scale;
	if (!isfinite(r) || r <= 0 || r >= stock.a) {
		return stock;
	}
	return (struct cepheus_zoom_radii){ r, r, r, r };
}

/* During opening the destination is the app. Preserve each corner supplied
 * by the parent modifier, including a zero radius on a square display. */
static struct cepheus_zoom_radii
cepheus_open_shape(struct cepheus_zoom_radii stock, struct cepheus_zoom_radii app)
{
	if (!isfinite(stock.a) || stock.a <= 0 || stock.a != stock.b || stock.a != stock.c || stock.a != stock.d ||
	    !(app.a >= 0 && app.a < stock.a && app.b >= 0 && app.b < stock.a &&
	    app.c >= 0 && app.c < stock.a && app.d >= 0 && app.d < stock.a)) {
		return stock;
	}
	return app;
}

#ifdef HAKIOS_SB_PORT_ABI_24B156
/* 24B156 uses SBFullScreenToHomeIconZoomSwitcherModifier in both directions.
 * transitionWillBegin selects the to-app reset delay for direction 0, to-home for 1.
 * Starting at phase 3, cornerRadiiForIndex: at 0x227118cbc uses half the short
 * side of the genie window for the zoomed icon until the reset timer fires.
 * Closing (direction 1) multiplies that radius by _homeScreenIconScale.
 * At reset, the home branch (0x227118e08) uses iconRadius / scaleForIndex: * iconScale.
 * Opening (direction 0) keeps the icon radius in phase 2. At phase 3 and
 * later the post-reset path calls [super cornerRadiiForIndex:] (0x227118e54).
 * didMoveToParentModifier: sets the reset flag immediately for Reduce Motion. */
static struct {
	Class owner;
	ptrdiff_t direction, genie, reset, widget, frame, radius, scale;
} cepheus_zoom;
static struct cepheus_zoom_radii (*cepheus_original_radii)(id, SEL, unsigned long long);

/* SpringBoard's stderr can be closed on the phone. Keep output bounded to
 * installation and the first occurrence of each state per direction. */
static void
cepheus_zoom_log(const char *fmt, ...)
{
	char line[384];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n > 0) {
		int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
		write(fd >= 0 ? fd : 2, line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
		if (fd >= 0) close(fd);
	}
}

static struct cepheus_zoom_radii
cepheus_zoom_corners(id self, SEL cmd, unsigned long long index)
{
	struct cepheus_zoom_radii stock = cepheus_original_radii(self, cmd, index);
	struct cepheus_zoom_radii result = stock;
	const unsigned char *bytes = (const unsigned char *)self;
	unsigned long long direction;
	CGRect icon;
	double radius, scale, layout_scale = 0;
	static unsigned logged[2];

	memcpy(&direction, bytes + cepheus_zoom.direction, sizeof(direction));
	if (direction > 1) {
		return stock;
	}
	unsigned long long phase = SEND(unsigned long long, self, "transitionPhase");
	bool target = SEND1(bool, self, "_isIndexZoomAppLayout:", unsigned long long, index);
	bool genie = bytes[cepheus_zoom.genie], reset = bytes[cepheus_zoom.reset], widget = bytes[cepheus_zoom.widget];
	memcpy(&icon, bytes + cepheus_zoom.frame, sizeof(icon));
	memcpy(&radius, bytes + cepheus_zoom.radius, sizeof(radius));
	memcpy(&scale, bytes + cepheus_zoom.scale, sizeof(scale));
	bool active = target && phase >= 3 && genie && !reset && !widget;
	if (active && direction == 1) {
		layout_scale = SEND1(double, self, "scaleForIndex:", unsigned long long, index);
		result = cepheus_close_shape(stock, scale, layout_scale, radius);
	} else if (active) {
		/* Start the super lookup above the method's owner, even on a subclass. */
		struct objc_super parent = { self, class_getSuperclass(cepheus_zoom.owner) };
		if (parent.super_class) {
			struct cepheus_zoom_radii app = ((struct cepheus_zoom_radii (*)(struct objc_super *, SEL,
			    unsigned long long))objc_msgSendSuper)(&parent, cmd, index);
			result = cepheus_open_shape(stock, app);
		}
	}
	/* One bit per condition and phase group, at most 18 messages per direction. */
	unsigned state = !target ? 0 : widget ? 1 : !genie ? 2 : reset ? 3 : result.a < stock.a ? 4 : 5;
	unsigned bit = 1u << (state * 3 + (phase < 3 ? 0 : phase == 3 ? 1 : 2));
	if (!(__atomic_fetch_or(&logged[direction], bit, __ATOMIC_RELAXED) & bit)) {
		const char *action = direction ? "close" : "open";
		double window_side = direction == 0 && active ? 2 * stock.a :
		    layout_scale > 0 && scale > 0 ? 2 * stock.a / scale : 0;
		cepheus_zoom_log("hakios: app %s shape: %s phase=%llu index=%llu target=%d genie=%d reset=%d widget=%d "
		    "stock=%.2f/%.2f/%.2f/%.2f windowSide=%.2f icon=%.2fx%.2f r=%.2f scale=%.3f layoutScale=%.6f "
		    "out=%.2f/%.2f/%.2f/%.2f mach=%llu\n",
		    action, action, phase, index, target, genie, reset, widget, stock.a, stock.b, stock.c, stock.d, window_side,
		    icon.size.width, icon.size.height, radius, scale, layout_scale, result.a, result.b, result.c, result.d,
		    mach_absolute_time());
	}
	return result;
}

static bool
cepheus_zoom_abi(Class cls, const char *name, const char *type)
{
	Method method = class_getInstanceMethod(cls, sel_registerName(name));
	const char *actual = method ? method_getTypeEncoding(method) : NULL;

	if (!actual || strcmp(actual, type) != 0) {
		cepheus_zoom_log("hakios: app close shape: method %s ABI %s expected %s, left alone\n",
		    name, actual ? actual : "missing", type);
		return false;
	}
	return true;
}

static bool
cepheus_zoom_ivar(Class cls, const char *name, const char *type, ptrdiff_t *offset)
{
	Ivar field = class_getInstanceVariable(cls, name);
	const char *actual = field ? ivar_getTypeEncoding(field) : NULL;

	if (!actual || strcmp(actual, type) != 0) {
		cepheus_zoom_log("hakios: app close shape: ivar %s ABI %s expected %s, left alone\n",
		    name, actual ? actual : "missing", type);
		return false;
	}
	*offset = ivar_getOffset(field);
	return true;
}

static void
cepheus_zoom_install(bool retry)
{
	const char *name = "SBFullScreenToHomeIconZoomSwitcherModifier";
	const char *method = "cornerRadiiForIndex:";
	const char *rect = "{CGRect=\"origin\"{CGPoint=\"x\"d\"y\"d}\"size\"{CGSize=\"width\"d\"height\"d}}";
	Class cls = objc_getClass(name);

	if (!cls) {
		cepheus_zoom_log("hakios: app close shape: class missing, %s\n", retry ? "retry on main queue" : "left alone");
		if (retry) {
			dispatch_async(dispatch_get_main_queue(), ^{ cepheus_zoom_install(false); });
		}
		return;
	}
	if (cepheus_zoom_abi(cls, method, "{UIRectCornerRadii=dddd}24@0:8Q16") &&
	    cepheus_zoom_abi(cls, "_isIndexZoomAppLayout:", "B24@0:8Q16") &&
	    cepheus_zoom_abi(cls, "transitionPhase", "Q16@0:8") &&
	    cepheus_zoom_abi(cls, "scaleForIndex:", "d24@0:8Q16") &&
	    cepheus_zoom_ivar(cls, "_direction", "Q", &cepheus_zoom.direction) &&
	    cepheus_zoom_ivar(cls, "_genieEnabled", "B", &cepheus_zoom.genie) &&
	    cepheus_zoom_ivar(cls, "_hasResetCornerRadius", "B", &cepheus_zoom.reset) &&
	    cepheus_zoom_ivar(cls, "_homeScreenIconIsWidget", "B", &cepheus_zoom.widget) &&
	    cepheus_zoom_ivar(cls, "_homeScreenIconFrame", rect, &cepheus_zoom.frame) &&
	    cepheus_zoom_ivar(cls, "_homeScreenIconCornerRadius", "d", &cepheus_zoom.radius) &&
	    cepheus_zoom_ivar(cls, "_homeScreenIconScale", "d", &cepheus_zoom.scale)) {
		uintptr_t expected = 0x227118cbcUL;
		IMP scale = method_getImplementation(class_getInstanceMethod(cls, sel_registerName("scaleForIndex:")));
		if (!scale || (uintptr_t)scale != 0x227118a18UL + slide) {
			cepheus_zoom_log("hakios: app close shape: scaleForIndex: IMP=%#lx expected=0x227118a18, left alone\n",
			    scale ? (uintptr_t)scale - slide : 0UL);
			return;
		}
		cepheus_zoom.owner = cls;
		if (replace_method(name, method, expected, (IMP)cepheus_zoom_corners, (IMP *)&cepheus_original_radii)) {
			cepheus_zoom_log("hakios: app close shape: 24B156 icon zoom installed IMP=%#lx ABI and ivars OK\n", expected);
		} else {
			IMP found = method_getImplementation(class_getInstanceMethod(cls, sel_registerName(method)));
			cepheus_zoom_log("hakios: app close shape: IMP=%#lx expected=%#lx, left alone\n",
			    found ? (uintptr_t)found - slide : 0UL, expected);
		}
	}
}

static void
cepheus_close_shape_install(void)
{
	cepheus_zoom_install(true);
}
#endif
