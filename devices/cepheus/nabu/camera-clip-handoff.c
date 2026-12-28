/* Export an independent RAM copy before Camera passes the URL to Photos.
 * The original file and its track orientation belong to the stock writer. */
#ifdef HAKIOS_CEPHEUS_VIDEO
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define CLIP_DIRECTORY "/private/var/mobile/Media"
#define CLIP_NAME "RWCAM-TEST.MOV"
#define CLIP_LIMIT (160 * 1024 * 1024)

static void
clip_log(const char *format, ...) __printflike(1, 2);

static void
clip_log(const char *format, ...)
{
	int saved = errno;
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	if (fd >= 0) {
		char line[240];
		va_list args;
		va_start(args, format);
		vsnprintf(line, sizeof(line), format, args);
		va_end(args);
		(void)write(fd, line, strlen(line));
		close(fd);
	}
	errno = saved;
}

static bool
clip_ram(int fd)
{
	struct statfs fs;
	if (fstatfs(fd, &fs) != 0) return false;
	if (strcmp(fs.f_fstypename, "ramfs") || strcmp(fs.f_mntfromname, "ramfs") ||
	    (strcmp(fs.f_mntonname, "/private/var") && strcmp(fs.f_mntonname, "/private/var/"))) {
		errno = EXDEV;
		return false;
	}
	return true;
}

struct clip_box {
	off_t start, end; /* payload, excluding the atom header */
};

static bool
clip_next_box(int fd, struct clip_box *parent, uint32_t *kind, struct clip_box *child)
{
	off_t pos = parent->start, left = parent->end - pos;
	uint32_t box[2];
	if (left < 8 || pread(fd, box, 8, pos) != 8) return false;
	uint64_t bytes = CFSwapInt32BigToHost(box[0]);
	unsigned header = 8;
	if (bytes == 1) {
		if (left < 16 || pread(fd, &bytes, 8, pos + 8) != 8) return false;
		bytes = CFSwapInt64BigToHost(bytes);
		header = 16;
	} else if (!bytes) {
		bytes = (uint64_t)left;
	}
	if (bytes < header || bytes > (uint64_t)left) return false;
	*kind = CFSwapInt32BigToHost(box[1]);
	child->start = pos + header;
	child->end = parent->start = pos + (off_t)bytes;
	return true;
}

static bool
clip_one_box(int fd, struct clip_box parent, uint32_t wanted, struct clip_box *result)
{
	bool found = false;
	while (parent.start < parent.end) {
		uint32_t kind;
		struct clip_box box;
		if (!clip_next_box(fd, &parent, &kind, &box)) return false;
		if (kind != wanted) continue;
		if (found) return false;
		*result = box;
		found = true;
	}
	return found;
}

/* Validate all sibling boundaries before changing anything. Camera also
 * writes audio and metadata tracks, whose tkhd matrices must stay intact. */
static bool
clip_video_header(int fd, off_t length, struct clip_box *video)
{
	struct clip_box file = {0, length}, movie = {0};
	bool ftyp = false, mdat = false, found = false;
	while (file.start < file.end) {
		uint32_t kind;
		struct clip_box box;
		if (!clip_next_box(fd, &file, &kind, &box)) return false;
		if (kind == 'ftyp') {
			char brand[4];
			if (ftyp || box.end - box.start < 8 || pread(fd, brand, 4, box.start) != 4 ||
			    memcmp(brand, "qt  ", 4)) return false;
			ftyp = true;
		} else if (kind == 'moov') {
			if (movie.start) return false;
			movie = box;
		} else if (kind == 'mdat' && box.end > box.start) {
			mdat = true;
		}
	}
	if (!ftyp || !mdat) return false;
	while (movie.start < movie.end) {
		uint32_t kind;
		struct clip_box track, media, handler;
		if (!clip_next_box(fd, &movie, &kind, &track)) return false;
		if (kind != 'trak') continue;
		char type[4];
		if (!clip_one_box(fd, track, 'mdia', &media) || !clip_one_box(fd, media, 'hdlr', &handler) ||
		    handler.end - handler.start < 12 || pread(fd, type, 4, handler.start + 8) != 4) return false;
		if (memcmp(type, "vide", 4)) continue;
		if (found || !clip_one_box(fd, track, 'tkhd', video)) return false;
		found = true;
	}
	return found;
}

static bool
clip_same_source(int fd, const struct stat *before, struct stat *after)
{
	if (fstat(fd, after)) return false;
	if (after->st_size == before->st_size && after->st_nlink == 1 &&
	    after->st_mtimespec.tv_sec == before->st_mtimespec.tv_sec &&
	    after->st_mtimespec.tv_nsec == before->st_mtimespec.tv_nsec) return true;
	errno = EIO;
	return false;
}

/* Read the stock portrait matrix before copying the finalized file. */
static bool
clip_portrait(int fd, const struct stat *src, const char **result)
{
	struct clip_box video;
	uint8_t version;
	*result = "boxes";
	errno = EINVAL;
	if (!clip_video_header(fd, src->st_size, &video) || video.start == video.end ||
	    pread(fd, &version, 1, video.start) != 1 || version > 1) return false;

	*result = "geometry";
	off_t pos = video.start + (version ? 52 : 40);
	uint32_t fields[11];
	if (video.end - pos != sizeof(fields) || pread(fd, fields, sizeof(fields), pos) != sizeof(fields)) return false;
	for (unsigned i = 0; i < 11; i++) fields[i] = CFSwapInt32BigToHost(fields[i]);
	const uint32_t one = 1u << 16;
	uint32_t w = fields[9], h = fields[10];
	if (!((w == 1920 * one && h == 1080 * one) || (w == 1280 * one && h == 720 * one))) return false;
	*result = "matrix";
	const uint32_t portrait[9] = {0, one, 0, -one, 0, 0, h, 0, 1u << 30};
	if (memcmp(fields, portrait, sizeof(portrait))) return false;
	clip_log("hakios: Camera: movie source %ux%u rotation=stock90\n", w / one, h / one);
	return true;
}

static bool
clip_copy(int source, int dest, off_t length)
{
	uint8_t buf[32768];
	while (length > 0) {
		size_t want = length < (off_t)sizeof(buf) ? (size_t)length : sizeof(buf);
		ssize_t got = read(source, buf, want);
		if (got < 0 && errno == EINTR) continue;
		if (!got) errno = EIO;
		if (got <= 0) return false;
		for (ssize_t pos = 0; pos < got;) {
			ssize_t wrote = write(dest, buf + pos, (size_t)(got - pos));
			if (wrote < 0 && errno == EINTR) continue;
			if (!wrote) errno = EIO;
			if (wrote <= 0) return false;
			pos += wrote;
		}
		length -= got;
	}
	return true;
}


static void
clip_handoff(id url)
{
	int saved = errno;
	char path[PATH_MAX];
	struct stat src = {0};
	int in = -1;
	char tmp[64];
	struct stat after, dst;
	int dir = -1, out = -1;
	bool staged = false;
	const char *result = "url";
	if (!url || !((BOOL (*)(id, SEL))objc_msgSend)(url, sel_registerName("isFileURL")) ||
	    !CFURLGetFileSystemRepresentation((CFURLRef)url, true, (UInt8 *)path, sizeof(path))) {
		errno = EINVAL;
		goto finish;
	}
	result = "source";
	in = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (in < 0 || fstat(in, &src) || !clip_ram(in)) goto finish;
	if (!S_ISREG(src.st_mode) || src.st_nlink != 1 || src.st_size < 24) {
		errno = EINVAL;
		goto finish;
	}
	if (!clip_portrait(in, &src, &result)) goto finish;
	if (src.st_size > CLIP_LIMIT) {
		result = "export-limit";
		errno = EFBIG;
		goto finish;
	}
	result = "directory";
	dir = open(CLIP_DIRECTORY, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (dir < 0 || !clip_ram(dir)) goto finish;
	result = "stage";
	snprintf(tmp, sizeof(tmp), ".RWCAM-TEST-%d.partial", getpid());
	out = openat(dir, tmp, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (out < 0) goto finish;
	staged = true;
	if (!clip_ram(out) || fstat(out, &dst)) goto finish;
	if (src.st_dev != dst.st_dev || !S_ISREG(dst.st_mode) || dst.st_nlink != 1) {
		errno = EXDEV;
		goto finish;
	}
	result = "copy";
	if (!clip_copy(in, out, src.st_size) || !clip_same_source(in, &src, &after) || fstat(out, &dst)) goto finish;
	if (dst.st_size != src.st_size) {
		errno = EIO;
		goto finish;
	}
	result = "publish";
	int closed = close(out);
	out = -1;
#ifdef CEPHEUS_TRIO
	/* Publish each completed copy once, without replacing an earlier one. */
	static unsigned handed;
	unsigned number = __atomic_add_fetch(&handed, 1, __ATOMIC_RELAXED);
	char name[] = "RWCAM-TST0.MOV";
	if (number > 3) goto finish;
	name[9] += number;
#else
	const char *name = CLIP_NAME;
#endif
	if (closed || renameatx_np(dir, tmp, dir, name, RENAME_EXCL)) goto finish;
	staged = false;
	result = "ok";
	errno = 0;
finish:
	clip_log("hakios: Camera: movie handoff result=%s bytes=%lld errno=%d\n", result, (long long)src.st_size, errno);
	if (out >= 0) close(out);
	if (staged) unlinkat(dir, tmp, 0);
	if (dir >= 0) close(dir);
	if (in >= 0) close(in);
	errno = saved;
}

typedef void (*clip_start_fn)(id, SEL, id, id, id);
typedef void (*clip_finish_fn)(id, SEL, id, id, id, id);
static clip_start_fn original_start;
static clip_finish_fn original_finish;

static void
clip_start(id self, SEL selector, id output, id url, id connections)
{
	clip_log("hakios: Camera: movie started\n");
	original_start(self, selector, output, url, connections);
}

static void
clip_finish(id self, SEL selector, id output, id url, id connections, id error)
{
	long code = error ? ((long (*)(id, SEL))objc_msgSend)(error, sel_registerName("code")) : 0;
	clip_log("hakios: Camera: movie finished error=%ld\n", code);
	if (!error) clip_handoff(url);
	original_finish(self, selector, output, url, connections, error);
}

/* The delegate signatures in AVCaptureFileOutput.h. Match each argument and
 * the return type before replacing a method local to CAMCaptureEngine. */
static Method
clip_method(Class cls, const char *name, const char *signature)
{
	SEL sel = sel_registerName(name);
	Method method = class_getInstanceMethod(cls, sel);
	if (!method || method == class_getInstanceMethod(class_getSuperclass(cls), sel)) return NULL;
	const char *actual = method_getTypeEncoding(method);
	if (!actual) return NULL;
	for (; *actual; actual++) {
		if (*actual >= '0' && *actual <= '9') continue;
		if (*signature != *actual) return NULL;
		signature++;
	}
	return *signature ? NULL : method;
}

static void
clip_image_added(const struct mach_header *header, intptr_t slide)
{
	(void)header;
	(void)slide;
	static bool installed;
	if (installed) return;
	Class cls = objc_getClass("CAMCaptureEngine");
	if (!cls) return;
	installed = true;
	Method start = clip_method(cls, "captureOutput:didStartRecordingToOutputFileAtURL:fromConnections:", "v@:@@@");
	Method finish = clip_method(cls, "captureOutput:didFinishRecordingToOutputFileAtURL:fromConnections:error:", "v@:@@@@");
	if (start) {
		original_start = (clip_start_fn)method_getImplementation(start);
		method_setImplementation(start, (IMP)clip_start);
	}
	if (finish) {
		original_finish = (clip_finish_fn)method_getImplementation(finish);
		method_setImplementation(finish, (IMP)clip_finish);
	}
	clip_log("hakios: Camera: movie hooks start=%d finish=%d\n", !!start, !!finish);
}

__attribute__((constructor)) static void
clip_initialize(void)
{
	const char *process = getprogname();
	if (process && !strcmp(process, "Camera")) _dyld_register_func_for_add_image(clip_image_added);
}
#endif
