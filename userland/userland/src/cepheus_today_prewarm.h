/*
 * 24B156 Home only. SBHTodayViewController starts with hideAllIcons and
 * restores it in cleanupViews. Its visible row pass creates the incoming
 * views synchronously. Stock SBIconListView.setPrefetchedGridCellIndexes:
 * reuses the visible set (empty here), materializes the extra icons, and
 * leaves their content hidden. The next stock row pass owns them again.
 * No synthetic appearance, scene activation, or changes to CoverSheet.
 */
#include <pthread.h>
#include <time.h>

static void (*today_unlock_original)(id, SEL, id);
static void (*today_cleanup_original)(id, SEL);
static id today_home_weak, today_controller_weak, today_list_weak;
static unsigned long today_generation;
static unsigned today_reports;

/*
 * 24B156. SBRootFolderView hands Today’s vertical list to both its own
 * horizontal prefetch calculation and Today’s row pass. The former can
 * clear rows that Today just prepared. Only change the temporary
 * list array used for the horizontal prefetch context. The independent
 * page loop still sets visibility. Today owns appearance and row layout.
 */
static id (*today_columns_original)(id, SEL);
static bool today_rows_enabled;

/*
 * Only while Home's Today controller is appearing. A prebuilt stack
 * still in Static can wait for the stock viewDidAppear pass to go Live.
 * Leave visibility, disappearance and teardown to SpringBoard. A
 * cancelled appearance keeps the ordinary hidden presentation.
 */
static void (*today_mode_original)(id, SEL, long);

/* Only a request for Live on an already Static stack can wait.
 * All storage is weak. Only the main queue reads and writes it.
 * A request has at most four predecessors and is never retried. */
static bool today_batch_enabled;
static void (*today_content_original)(id, SEL, unsigned long);
static struct today_slot {
	id stack, owner, icon, manager;
	uint64_t ticket, started;
} today_slots[5];
static uint64_t today_ticket;
static bool today_draining;
static unsigned today_batch_reports;

static void
today_drop(struct today_slot *slot)
{
	slot->ticket = 0;
	objc_storeWeak(&slot->stack, nil);
	objc_storeWeak(&slot->owner, nil);
	objc_storeWeak(&slot->icon, nil);
	objc_storeWeak(&slot->manager, nil);
}

static struct today_slot *
today_pending(id stack)
{
	for (unsigned i = 0; i < 5; i++)
		if (today_slots[i].ticket && objc_loadWeak(&today_slots[i].stack) == stack) return &today_slots[i];
	return NULL;
}

static void
today_stack_content(id stack, SEL cmd, unsigned long visibility)
{
	/* prepareForReuse also resets both content and presentation. */
	if (today_batch_enabled && visibility != 0 && pthread_main_np()) {
		struct today_slot *slot = today_pending(stack);
		if (slot) today_drop(slot);
	}
	today_content_original(stack, cmd, visibility);
}

static bool
today_still_visible(id stack, id owner, id icon, id manager)
{
	id home = objc_loadWeak(&today_home_weak);
	return stack && owner && icon && home && owner == SEND(id, home, "todayViewController") &&
	    manager && manager == SEND(id, home, "iconManager") && manager == SEND(id, owner, "iconManager") &&
	    SEND1(bool, manager, "isKindOfClass:", Class, objc_getClass("SBHIconManager")) &&
	    SEND(unsigned long, manager, "contentVisibility") == 0 &&
	    !SEND(bool, manager, "isIconDragging") && !SEND(bool, manager, "isEditing") &&
	    owner == SEND(id, stack, "parentViewController") && icon == SEND(id, stack, "icon") &&
	    SEND(long, owner, "location") == 1 && SEND(int, owner, "_appearState") == 2 &&
	    SEND(unsigned long, owner, "listViewContentVisibility") == 0 &&
	    SEND(unsigned long, stack, "contentVisibility") == 0 && SEND(long, stack, "presentationMode") == 2;
}

static void
today_drain(void)
{
	struct today_slot *first = NULL;
	for (unsigned i = 0; i < 5; i++)
		if (today_slots[i].ticket && (!first || today_slots[i].ticket < first->ticket)) first = &today_slots[i];
	if (!first) { today_draining = false; return; }
	uint64_t ticket = first->ticket, start = first->started;
	id stack = objc_loadWeak(&first->stack), owner = objc_loadWeak(&first->owner), icon = objc_loadWeak(&first->icon);
	bool valid = today_still_visible(stack, owner, icon, objc_loadWeak(&first->manager));
	if (first->ticket == ticket) {
		today_drop(first);
		if (valid) {
			uint64_t before = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
			today_mode_original(stack, sel_registerName("setPresentationMode:"), 0);
			if (today_batch_reports++ < 15)
				cepheus_zoom_log("hakios: Today batch: ticket=%llu wait=%llu took=%llu after=%ld\n",
				    (unsigned long long)ticket, (unsigned long long)((before - start) / 1000),
				    (unsigned long long)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - before) / 1000),
				    SEND(long, stack, "presentationMode"));
		}
	}
	/* An overdue request is checked on the next turn with no added spacing. */
	for (unsigned i = 0; i < 5; i++) {
		if (!today_slots[i].ticket) continue;
		uint64_t wait = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - today_slots[i].started;
		unsigned ms = wait >= 400 * NSEC_PER_MSEC ? 1 : 34;
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, ms * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ today_drain(); });
		return;
	}
	today_draining = false;
}

static bool
today_enqueue(id stack, id owner)
{
	id manager = SEND(id, owner, "iconManager"), icon = SEND(id, stack, "icon");
	if (!today_still_visible(stack, owner, icon, manager)) return false;
	if (today_pending(stack)) return true;
	for (unsigned i = 0; i < 5; i++) {
		struct today_slot *slot = &today_slots[i];
		if (slot->ticket) continue;
		objc_storeWeak(&slot->stack, stack);
		objc_storeWeak(&slot->owner, owner);
		objc_storeWeak(&slot->icon, icon);
		objc_storeWeak(&slot->manager, manager);
		slot->started = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
		slot->ticket = ++today_ticket;
		if (!today_draining) {
			today_draining = true;
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 17 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ today_drain(); });
		}
		return true;
	}
	return false;
}

static void
today_stack_mode(id stack, SEL cmd, long requested)
{
	long mode = requested;
	bool log = false;
	int state = -1;
	unsigned long content = 0;
	long prior = -1;
	if (pthread_main_np() && (requested == 0 || requested == 2)) {
		id home = objc_loadWeak(&today_home_weak);
		id owner = SEND(id, stack, "parentViewController");
		if (owner && home && owner == SEND(id, home, "todayViewController") &&
		    SEND1(bool, owner, "isKindOfClass:", Class, objc_getClass("SBTodayViewController")) &&
		    SEND(long, owner, "location") == 1) {
			state = SEND(int, owner, "_appearState");
			content = SEND(unsigned long, stack, "contentVisibility");
			prior = SEND(long, stack, "presentationMode");
			if (requested == 0 && prior == 2 && state == 1 && content == 3 &&
			    SEND(unsigned long, owner, "listViewContentVisibility") == 3) {
				id manager = SEND(id, owner, "iconManager");
				if (manager && manager == SEND(id, home, "iconManager") &&
				    SEND1(bool, manager, "isKindOfClass:", Class, objc_getClass("SBHIconManager")) &&
				    !SEND(bool, manager, "isIconDragging") && !SEND(bool, manager, "isEditing"))
					mode = 2;
			}
			if (today_batch_enabled && requested == 0 && prior == 2 && state == 2 &&
			    content == 0 && today_enqueue(stack, owner)) return;
			static unsigned reports[4];
			log = (unsigned)state < 4 && reports[state] < 5 && requested != prior;
			if (log) reports[state]++;
		}
	}
	if (today_batch_enabled && pthread_main_np()) {
		struct today_slot *slot = today_pending(stack);
		if (slot) today_drop(slot);
	}
	today_mode_original(stack, cmd, mode);
	if (log)
		cepheus_zoom_log("hakios: Today stack: state=%d content=%lu prior=%ld requested=%ld applied=%ld after=%ld\n",
		    state, content, prior, requested, mode, SEND(long, stack, "presentationMode"));
}

static id
today_horizontal_lists(id root, SEL cmd)
{
	id lists = today_columns_original(root, cmd);
	if (!pthread_main_np() || !lists || SEND(unsigned long, lists, "count") < 2 ||
	    SEND(bool, root, "isEditing") || SEND(bool, root, "isRotating") ||
	    SEND(bool, root, "isLeadingCustomViewPageHidden")) return lists;
	id home = objc_loadWeak(&today_home_weak);
	id owner = SEND(id, home, "todayViewController");
	if (!owner || owner != SEND(id, root, "leadingCustomViewController") ||
	    !SEND1(bool, owner, "isKindOfClass:", Class, objc_getClass("SBTodayViewController")) ||
	    SEND(long, owner, "location") != 1) return lists;
	id list = SEND(id, owner, "rootIconListView"); /* No loadView side effect. */
	if (!list || !SEND1(bool, list, "isKindOfClass:", Class, objc_getClass("SBIconListView")) ||
	    SEND(bool, list, "isPurged") || SEND(bool, list, "isEditing")) return lists;
	unsigned long at = SEND1(unsigned long, lists, "indexOfObjectIdenticalTo:", id, list);
	if (at >= SEND(unsigned long, lists, "count")) return lists;
	id manager = SEND(id, owner, "iconManager");
	if (!manager || manager != SEND(id, home, "iconManager") ||
	    !SEND1(bool, manager, "isKindOfClass:", Class, objc_getClass("SBHIconManager")) ||
	    SEND(bool, manager, "isIconDragging") || SEND(bool, manager, "isEditing")) return lists;
	/* On first layout, purged lists, or a new geometry with no visible
	 * rows, always leave the full native fallback available. A hidden
	 * prepared list may hold prefetched cells and no visible rows. */
	unsigned long made = SEND(unsigned long, list, "numberOfDisplayedIconViews");
	if (!made) return lists;
	unsigned long visible = SEND(unsigned long, SEND(id, list, "visibleGridCellIndexes"), "count");
	unsigned long visibility = SEND(unsigned long, owner, "listViewContentVisibility");
	if (!visible && (visibility != 2 ||
	    !SEND(unsigned long, SEND(id, list, "prefetchedGridCellIndexes"), "count"))) return lists;
	id filtered = SEND1(id, objc_getClass("NSMutableArray"), "arrayWithArray:", id, lists);
	if (!filtered) return lists;
	SEND1(void, filtered, "removeObjectAtIndex:", unsigned long, at);
	static unsigned reported;
	if (visibility < 4 && !(reported & (1U << visibility))) {
		reported |= 1U << visibility;
		cepheus_zoom_log("hakios: Today rows: content=%lu visible=%lu made=%lu\n", visibility, visible, made);
	}
	return filtered;
}

static bool
today_columns_install(void)
{
	const char *root = "SBRootFolderView", *name = "_iconListViewsForVisibleColumnRangeCalculation";
	Class cls = objc_getClass(root);
	SEL cmd = sel_registerName(name);
	Method inherited = cls ? class_getInstanceMethod(cls, cmd) : NULL;
	if (!inherited || (uintptr_t)method_getImplementation(inherited) != 0x1c60efb34UL + slide ||
	    !port_method_abi(root, name, "@16@0:8") ||
	    !port_method_abi(root, "leadingCustomViewController", "@16@0:8") ||
	    !port_method_abi(root, "isLeadingCustomViewPageHidden", "B16@0:8") ||
	    !port_method_abi(root, "isEditing", "B16@0:8") ||
	    !port_method_abi(root, "isRotating", "B16@0:8") ||
	    !port_method_abi("SBIconListView", "isPurged", "B16@0:8") ||
	    !port_method_abi("SBIconListView", "numberOfDisplayedIconViews", "Q16@0:8")) return false;
	/* Add an override to the root subclass only. Never change SBFolderView. */
	today_columns_original = (id (*)(id, SEL))method_getImplementation(inherited);
	return class_addMethod(cls, cmd, (IMP)today_horizontal_lists, method_getTypeEncoding(inherited));
}

static bool
today_can_prefetch(id home, id today)
{
	if (!home || !today || SEND(id, home, "todayViewController") != today ||
	    !SEND1(bool, today, "isKindOfClass:", Class, objc_getClass("SBTodayViewController")) ||
	    SEND(long, today, "location") != 1 || SEND(unsigned long, today, "listViewContentVisibility") != 2)
		return false;
	id manager = SEND(id, home, "iconManager");
	return manager && manager == SEND(id, today, "iconManager") &&
	    SEND1(bool, manager, "isKindOfClass:", Class, objc_getClass("SBHIconManager")) &&
	    SEND(unsigned long, manager, "contentVisibility") == 0 &&
	    !SEND(bool, manager, "isScrolling") && !SEND(bool, manager, "isEditing") &&
	    !SEND(bool, manager, "isIconDragging") && !SEND(bool, manager, "isShowingModalInteraction") &&
	    !SEND(bool, manager, "isShowingPullDownSearch") && !SEND(bool, manager, "hasOpenFolder") &&
	    !SEND(bool, manager, "isTodayViewEffectivelyVisible");
}

/* One icon per main-queue turn. Revalidate the live objects each time.
 * The queued blocks capture only numbers, never UI objects or scenes. */
static void
today_prefetch_step(unsigned long generation, unsigned step)
{
	if (!pthread_main_np() || generation != today_generation) return;
	id home = objc_loadWeak(&today_home_weak), today = objc_loadWeak(&today_controller_weak);
	if (!today_can_prefetch(home, today)) {
		if (today_reports++ < 16) cepheus_zoom_log("hakios: Today prefetch: skipped, Home not idle or Today not hidden\n");
		return;
	}
	uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	id list = step ? objc_loadWeak(&today_list_weak) : SEND(id, today, "listView");
	if (!list || generation != today_generation || !today_can_prefetch(home, today) ||
	    list != SEND(id, today, "rootIconListView") ||
	    !SEND1(bool, list, "isKindOfClass:", Class, objc_getClass("SBIconListView")) ||
	    SEND(bool, list, "isEditing") ||
	    SEND(unsigned long, SEND(id, list, "visibleGridCellIndexes"), "count") != 0) return;
	if (!step) objc_storeWeak(&today_list_weak, list);
	id icons = SEND(id, list, "icons");
	if (!icons || !class_respondsToSelector(object_getClass(icons), sel_registerName("objectAtIndex:"))) return;
	unsigned long count = SEND(unsigned long, icons, "count");
	if (step >= count) return;
	id icon = SEND1(id, icons, "objectAtIndex:", unsigned long, step);
	unsigned long index = SEND1(unsigned long, list, "gridCellIndexForIcon:", id, icon);
	if (index >= 64) return;
	id previous = SEND(id, list, "prefetchedGridCellIndexes");
	if (!SEND1(bool, previous, "containsIndex:", unsigned long, index)) {
		id next = SEND(id, objc_getClass("NSMutableIndexSet"), "indexSet");
		if (!next) return;
		if (previous) SEND1(void, next, "addIndexes:", id, previous);
		SEND1(void, next, "addIndex:", unsigned long, index);
		SEND1(void, list, "setPrefetchedGridCellIndexes:", id, next);
		if (today_reports++ < 16) {
			id view = SEND1(id, list, "displayedIconViewForIcon:", id, icon);
			cepheus_zoom_log("hakios: Today prefetch: index=%lu made=%d visible=%lu content=%lu took=%llu us\n",
			    index, view != nil, SEND(unsigned long, SEND(id, list, "visibleGridCellIndexes"), "count"),
			    view ? SEND(unsigned long, view, "contentVisibility") : 99UL,
			    (unsigned long long)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1000));
		}
	}
	/* The verified Today layout shows up to five widgets on its first screen. */
	unsigned max_prefetch = today_rows_enabled ? 5 : 3;
	if (step + 1 < count && step + 1 < max_prefetch && generation == today_generation)
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 180 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
			today_prefetch_step(generation, step + 1);
		});
}

static void
today_schedule(id home, id today)
{
	if (today_batch_enabled)
		for (unsigned i = 0; i < 5; i++) if (today_slots[i].ticket) today_drop(&today_slots[i]);
	unsigned long generation = ++today_generation;
	objc_storeWeak(&today_home_weak, home);
	objc_storeWeak(&today_controller_weak, today);
	objc_storeWeak(&today_list_weak, nil);
	if (!today) return;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1200 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
		today_prefetch_step(generation, 0);
	});
}

static void
today_unlock(id self, SEL cmd, id notification)
{
	today_unlock_original(self, cmd, notification);
	if (pthread_main_np()) today_schedule(self, SEND(id, self, "todayViewController"));
}

static void
today_cleanup(id self, SEL cmd)
{
	today_cleanup_original(self, cmd);
	if (!pthread_main_np()) return;
	id home = objc_loadWeak(&today_home_weak);
	if (home && self == SEND(id, home, "todayViewController")) today_schedule(home, self);
}

static void
cepheus_today_prewarm_install(void)
{
	char args[2048] = "";
	size_t size = sizeof(args) - 1;
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) return;
	char *rest = args, *word;
	while ((word = strsep(&rest, " \t")) && strcmp(word, "sb_today=1") &&
	    strcmp(word, "sb_today=2") && strcmp(word, "sb_today=4") && strcmp(word, "sb_today=5") && strcmp(word, "sb_today=6")) {}
	if (!word) return;
	const char *home = "SBHomeScreenController", *today = "SBTodayViewController", *list = "SBIconListView";
	bool ok = port_method_abi(home, "_unlockAnimationDidFinish:", "v24@0:8@16") &&
	    port_method_abi(home, "iconManager", "@16@0:8") &&
	    port_method_abi(home, "todayViewController", "@16@0:8") &&
	    port_method_abi(today, "location", "q16@0:8") &&
	    port_method_abi(today, "cleanupViews", "v16@0:8") &&
	    port_method_abi(today, "iconManager", "@16@0:8") &&
	    port_method_abi(today, "listViewContentVisibility", "Q16@0:8") &&
	    port_method_abi(today, "listView", "@16@0:8") &&
	    port_method_abi(today, "rootIconListView", "@16@0:8") &&
	    port_method_abi(list, "isEditing", "B16@0:8") &&
	    port_method_abi(list, "gridCellIndexForIcon:", "Q24@0:8@16") &&
	    port_method_abi(list, "icons", "@16@0:8") &&
	    port_method_abi(list, "visibleGridCellIndexes", "@16@0:8") &&
	    port_method_abi(list, "prefetchedGridCellIndexes", "@16@0:8") &&
	    port_method_abi(list, "displayedIconViewForIcon:", "@24@0:8@16") &&
	    port_method_abi(list, "setPrefetchedGridCellIndexes:", "v24@0:8@16") &&
	    port_method_abi("SBIconView", "contentVisibility", "Q16@0:8") &&
	    port_method_abi("SBHIconManager", "contentVisibility", "Q16@0:8");
	const char *tests[] = {"isScrolling", "isEditing", "isIconDragging", "isShowingModalInteraction",
	    "isShowingPullDownSearch", "hasOpenFolder", "isTodayViewEffectivelyVisible"};
	for (unsigned i = 0; ok && i < sizeof(tests) / sizeof(*tests); i++)
		ok = port_method_abi("SBHIconManager", tests[i], "B16@0:8");
	bool installed = ok &&
	    replace_method(home, "_unlockAnimationDidFinish:", 0x227a1cc90UL, (IMP)today_unlock, (IMP *)&today_unlock_original);
	bool repeat = installed &&
	    replace_method(today, "cleanupViews", 0x227586104UL, (IMP)today_cleanup, (IMP *)&today_cleanup_original);
	root_visibility_only = installed && strcmp(word, "sb_today=1") != 0 &&
	    port_method_abi("SBIconView", "location", "@16@0:8") &&
	    port_method_abi(list, "iconLocation", "@16@0:8");
	bool batch = !strcmp(word, "sb_today=6");
	if (root_visibility_only && (!strcmp(word, "sb_today=4") || !strcmp(word, "sb_today=5") || batch)) {
		today_rows_enabled = today_columns_install();
		cepheus_zoom_log("hakios: Today rows: enabled=%d\n", today_rows_enabled);
	}
	if (today_rows_enabled && (!strcmp(word, "sb_today=5") || batch)) {
		const char *stack = "SBHWidgetStackViewController";
		bool moving = port_method_abi(today, "_appearState", "i16@0:8") &&
		    port_method_abi(stack, "presentationMode", "q16@0:8") &&
		    port_method_abi(stack, "contentVisibility", "Q16@0:8") &&
		    port_method_abi(stack, "parentViewController", "@16@0:8") &&
		    port_method_abi(stack, "setPresentationMode:", "v24@0:8q16") &&
		    replace_method(stack, "setPresentationMode:", 0x1c604ad20UL,
		        (IMP)today_stack_mode, (IMP *)&today_mode_original);
		if (batch && moving) {
			today_batch_enabled = port_method_abi(stack, "icon", "@16@0:8") &&
			    port_method_abi(stack, "setContentVisibility:", "v24@0:8Q16") &&
			    replace_method(stack, "setContentVisibility:", 0x1c604acfcUL,
			        (IMP)today_stack_content, (IMP *)&today_content_original);
			cepheus_zoom_log("hakios: Today batch: enabled=%d\n", today_batch_enabled);
		}
		cepheus_zoom_log("hakios: Today stack: enabled=%d\n", moving);
	}
	cepheus_zoom_log("hakios: Today prefetch: unlock=%d repeat=%d scoped=%d\n",
	    installed, repeat, root_visibility_only);
}
