/* Included in the pinned OpenDuet source. Observe the actual ABL tree in
 * read_tree(), never a packaged DTB or a request supplied by XNU. All
 * failures suppress the optional descriptor and leave the normal boot path. */
#define VP_BASE 0x97600000ull
#define VP_END  0x97b00000ull
enum vp_node { VP_NONE, VP_ROOT, VP_RES, VP_SOC, VP_MEM, VP_PIL, VP_VIDC, VP_SMMU, VP_NS, VP_CP };
struct vp_rule {
	unsigned node;
	const char *key, *text;
	unsigned length;
	uint32_t words[4];
};
#define VP_TEXT(n,k,t) {n,k,t,sizeof(t),{0}}
#define VP_CELLS(n,k,...) {n,k,NULL,sizeof((uint32_t[]){__VA_ARGS__}),{__VA_ARGS__}}
#define VP_EMPTY(n,k) {n,k,NULL,0,{0}}
/* Handles are pinned to this kit's DTB. Renumbering needs a new review. */
static const struct vp_rule vp_rules[] = {
	VP_TEXT(VP_ROOT,"model","CEPHEUS"), VP_CELLS(VP_ROOT,"qcom,msm-id",339,0x20000),
	VP_CELLS(VP_ROOT,"#address-cells",2), VP_CELLS(VP_ROOT,"#size-cells",2),
	VP_CELLS(VP_RES,"#address-cells",2), VP_CELLS(VP_RES,"#size-cells",2), VP_EMPTY(VP_RES,"ranges"),
	VP_CELLS(VP_SOC,"#address-cells",1), VP_CELLS(VP_SOC,"#size-cells",1),
	VP_CELLS(VP_SOC,"ranges",0,0,0,0xffffffff),
	VP_TEXT(VP_MEM,"compatible","removed-dma-pool"), VP_EMPTY(VP_MEM,"no-map"),
	VP_CELLS(VP_MEM,"reg",0,VP_BASE,0,VP_END - VP_BASE), VP_CELLS(VP_MEM,"phandle",0x88),
	VP_TEXT(VP_PIL,"compatible","qcom,pil-tz-generic"), VP_CELLS(VP_PIL,"reg",0xaae0000,0x4000),
	VP_TEXT(VP_PIL,"qcom,firmware-name","venus"), VP_CELLS(VP_PIL,"qcom,pas-id",9),
	VP_CELLS(VP_PIL,"memory-region",0x88),
	VP_TEXT(VP_VIDC,"compatible","qcom,msm-vidc\0qcom,sm8150-vidc"),
	VP_CELLS(VP_VIDC,"reg",0xaa00000,0x200000),
	VP_TEXT(VP_SMMU,"compatible","qcom,qsmmu-v500"), VP_CELLS(VP_SMMU,"#iommu-cells",2),
	VP_CELLS(VP_SMMU,"phandle",0x26), VP_CELLS(VP_SMMU,"reg",0x15000000,0x100000,0x15182000,0x20),
	VP_TEXT(VP_NS,"compatible","qcom,msm-vidc,context-bank"), VP_TEXT(VP_NS,"label","venus_ns"),
	VP_CELLS(VP_NS,"iommus",0x26,0x2300,0x60), VP_CELLS(VP_NS,"virtual-addr-pool",0x25800000,0xba800000),
	VP_TEXT(VP_CP,"compatible","qcom,msm-vidc,context-bank"), VP_TEXT(VP_CP,"label","venus_sec_non_pixel"),
	VP_CELLS(VP_CP,"iommus",0x26,0x2304,0x60), VP_CELLS(VP_CP,"virtual-addr-pool",0x01000000,0x24800000),
	VP_EMPTY(VP_CP,"qcom,secure-context-bank")
};
#define VP_RULES (sizeof(vp_rules) / sizeof(*vp_rules))
_Static_assert(VP_RULES < 64, "Venus rule bitmap");
static struct {
	unsigned stack[16], nodes, statuses;
	uint64_t fields;
	int invalid, verified, published;
} vp;

static int vp_equal(const char *a, const char *b)
{
	while (*b && *a == *b) { a++; b++; }
	return *a == *b;
}

static void vp_begin(int depth, const char *name)
{
	unsigned parent = depth ? vp.stack[depth-1] : VP_NONE, n = VP_NONE;
	if (!depth && !*name) n = VP_ROOT;
	else if (parent == VP_ROOT && vp_equal(name,"reserved-memory")) n = VP_RES;
	else if (parent == VP_ROOT && vp_equal(name,"soc")) n = VP_SOC;
	else if (parent == VP_RES && (vp_equal(name,"pil_video_region") ||
	    vp_equal(name,"pil_video_region@97600000"))) n = VP_MEM;
	else if (parent == VP_SOC && vp_equal(name,"qcom,venus@aae0000")) n = VP_PIL;
	else if (parent == VP_SOC && vp_equal(name,"qcom,vidc@aa00000")) n = VP_VIDC;
	else if (parent == VP_SOC && vp_equal(name,"apps-smmu@0x15000000")) n = VP_SMMU;
	else if (parent == VP_VIDC && vp_equal(name,"non_secure_cb")) n = VP_NS;
	else if (parent == VP_VIDC && vp_equal(name,"secure_non_pixel_cb")) n = VP_CP;
	vp.stack[depth] = n;
	if (n && (vp.nodes & (1u << n))) vp.invalid = 1;
	vp.nodes |= 1u << n;
}

static int vp_property(int depth, const char *key, const uint8_t *v, uint32_t len)
{
	unsigned n = vp.stack[depth];
	if (n && vp_equal(key,"status")) {
		if (vp.statuses & (1u << n)) return 0;
		vp.statuses |= 1u << n;
		return (len == 3 && bytes_same(v,"ok",3)) || (len == 5 && bytes_same(v,"okay",5));
	}
	if ((n == VP_MEM && vp_equal(key,"reusable")) ||
	    (n == VP_NS && vp_equal(key,"qcom,secure-context-bank")) ||
	    (n == VP_PIL && (vp_equal(key,"qcom,pil-no-auth") || vp_equal(key,"qcom,mem-protect-id") ||
	    vp_equal(key,"qcom,signal-aop") || vp_equal(key,"qcom,mas-crypto"))) ||
	    (n == VP_VIDC && (vp_equal(key,"qcom,use-non-secure-pil") || vp_equal(key,"qcom,fw-bias"))))
		return 0;
	if (depth && vp.stack[depth-1] == VP_RES && vp_equal(key,"reg") && (!len || len % 16)) return 0;
	if (n) for (unsigned i = 0; i < VP_RULES; i++) {
		const struct vp_rule *r = vp_rules + i;
		if (r->node != n || !vp_equal(r->key,key)) continue;
		if ((vp.fields & (1ull << i)) || len != r->length) return 0;
		vp.fields |= 1ull << i;
		if (r->text) return bytes_same(v,r->text,len);
		for (unsigned j = 0; j < len / 4; j++) if (be32(v + 4*j) != r->words[j]) return 0;
		return 1;
	}
	/* Detect aliases and competing consumers regardless of node order. */
	if (vp_equal(key,"phandle") || vp_equal(key,"linux,phandle"))
		return len == 4 && be32(v) != 0x88 && be32(v) != 0x26;
	if (vp_equal(key,"qcom,pas-id")) return len == 4 && be32(v) != 9;
	if (vp_equal(key,"memory-region")) {
		if (len % 4) return 0;
		for (unsigned j = 0; j < len; j += 4) if (be32(v+j) == 0x88) return 0;
	}
	if (vp_equal(key,"label") && ((len == sizeof("venus_ns") && bytes_same(v,"venus_ns",len)) ||
	    (len == sizeof("venus_sec_non_pixel") && bytes_same(v,"venus_sec_non_pixel",len)))) return 0;
	if (vp_equal(key,"iommus")) {
		if (len % 12) return 0;
		for (unsigned j = 0; j < len; j += 12) {
			if (be32(v+j) != 0x26) continue;
			uint32_t sid = be32(v+j+4), mask = be32(v+j+8) | 0x60;
			if (!((sid ^ 0x2300) & ~mask) || !((sid ^ 0x2304) & ~mask)) return 0;
		}
	}
	return 1;
}

static int vp_overlap(uint64_t a, uint64_t b)
{
	return b < a || (a < VP_END && b > VP_BASE && a != b);
}

/* VP_VERIFY: located after OpenDuet's allocator and framebuffer helpers. */
static int vp_verify(const uint8_t *dtb, uint8_t *base, uint64_t image_bytes)
{
	const struct duet_config *c = &duet_config;
	uint64_t tree = (uintptr_t)dtb, image = (uintptr_t)base;
	unsigned matches = 0;
	if (!(c->flags & DUET_CEPHEUS_GPU) || (c->flags & DUET_IN_RAMDISK) || vp.invalid ||
	    vp.fields != ((1ull << VP_RULES) - 1) || reserved_count >= MAX_RANGES || ram_count >= MAX_RANGES ||
	    vp_overlap(initrd_base,initrd_end) || vp_overlap(tree,tree + be32(dtb+4)) ||
	    vp_overlap(image,image + image_bytes) || vp_overlap(c->payload_base,c->payload_base + c->payload_max) ||
	    in_fb(VP_BASE,VP_END) || (screen_told && vp_overlap(screen_told,
	    screen_told + (uint64_t)c->fb_stride * c->fb_height * 4))) return 0;
	for (unsigned i = 0; i < reserved_count; i++) {
		if (!vp_overlap(reserved[i].base,reserved[i].end)) continue;
		if (reserved[i].base != VP_BASE || reserved[i].end != VP_END) return 0;
		matches++;
	}
	for (unsigned i = 0; i < usable_count; i++)
		if (vp_overlap(usable[i].base,usable[i].end)) return 0;
	return matches == 1;
}
