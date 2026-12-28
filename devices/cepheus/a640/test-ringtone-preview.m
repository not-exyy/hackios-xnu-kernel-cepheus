/* Offline routing checks for test-audio-hal.sh with fake alerts and no device access. */
#import <Foundation/Foundation.h>
#include <assert.h>
#include <fcntl.h>
#define open(...) (-1) /* diagnostics go to standard error on the host */
#include "../../../components/audio/inject_ringtone_preview.m"
#undef open

@interface TestConfiguration : NSObject <PreviewConfiguration>
@property(nonatomic) BOOL isForPreview, shouldRepeat;
@property(nonatomic) long long targetDevice;
@property(nonatomic, copy) NSURL *externalToneFileURL;
@property(nonatomic) unsigned long long externalToneMediaLibraryItemIdentifier;
@end
@implementation TestConfiguration
@end

@interface TestAlert : NSObject <PreviewAlert>
@property(nonatomic, strong) TestConfiguration *configuration;
@property(nonatomic, copy) NSString *toneIdentifier;
@property(nonatomic) long long type;
@end
@implementation TestAlert
@end

static NSString *resolved;
static TestAlert *playing;
static long long initial;
static int calls, lookups, created;
static BOOL valid_sound;

@interface TestSound : NSObject <PreviewSystemSound>
@end
@implementation TestSound
- (instancetype)initWithSoundFileURL:(NSURL *)url soundID:(uint32_t)identifier requiresLongFormPlayback:(BOOL)longForm
{
	assert(url.fileURL && [url.path isEqualToString:resolved]);
	assert(identifier == UINT32_MAX && longForm);
	created++;
	return [super init];
}
- (BOOL)isValid
{
	return valid_sound;
}
@end

static id
stock_sound(id self, SEL selector, id<PreviewAlert> alert, NSString *alternate)
{
	assert(self == [TestSound class] && selector && alert && (!alternate || alternate.length));
	return @"stock";
}

@interface TestManager : NSObject <PreviewToneManager>
@end
@implementation TestManager
+ (id<PreviewToneManager>)sharedToneManager
{
	return [TestManager new];
}
- (NSString *)filePathForToneIdentifier:(NSString *)identifier
{
	assert([identifier isEqualToString:playing.toneIdentifier]);
	lookups++;
	return resolved;
}
@end

static long long
stock(id self, SEL selector, id<PreviewAlert> alert)
{
	assert(self == [TestManager class] && selector == sel_registerName("_playbackBackEndForAlert:"));
	assert(alert == playing);
	calls++;
	return initial;
}

static void
check(long long before, long long after, int expected_lookups)
{
	initial = before;
	calls = lookups = 0;
	NSString *identifier = playing.toneIdentifier;
	assert(preview_backend([TestManager class], sel_registerName("_playbackBackEndForAlert:"), playing) == after);
	assert(calls == 1 && lookups == expected_lookups);
	assert(playing.toneIdentifier == identifier);
}

int
main(void)
{
	@autoreleasepool {
		original_backend = stock;
		manager_class = [TestManager class];
		original_sound = stock_sound;
		sound_class = [TestSound class];
		SEL sound = sel_registerName("_soundForAlert:toneIdentifierForDeemphasizingAlert:");
		playing = [TestAlert new];
		TestConfiguration *config = [TestConfiguration new];
		playing.configuration = config;
		playing.type = 1;
		playing.toneIdentifier = @"system:Radial";
		resolved = @"/Library/Ringtones/Radial-EncoreInfinitum.m4r";

		check(QueuePlayer, QueuePlayer, 0); /* actual alert */
		config.isForPreview = YES;
		check(QueuePlayer, SystemSound, 1);
		assert([sound_for_alert(sound_class, sound, playing, nil) isEqual:@"stock"] && !created);
		check(SystemSound, SystemSound, 0);
		check(2, 2, 0); /* paired device */
		check(99, 99, 0);
		config.shouldRepeat = YES;
		check(QueuePlayer, QueuePlayer, 0);
		config.shouldRepeat = NO;
		config.targetDevice = 1;
		check(QueuePlayer, QueuePlayer, 0);
		config.targetDevice = 0;
		config.externalToneFileURL = [NSURL fileURLWithPath:resolved];
		check(QueuePlayer, QueuePlayer, 0);
		config.externalToneFileURL = nil;
		config.externalToneMediaLibraryItemIdentifier = 1;
		check(QueuePlayer, QueuePlayer, 0);
		config.externalToneMediaLibraryItemIdentifier = 0;
		playing.toneIdentifier = @"custom:Radial";
		check(QueuePlayer, QueuePlayer, 0);
		playing.toneIdentifier = nil;
		check(QueuePlayer, QueuePlayer, 0);
		playing.toneIdentifier = @"";
		check(QueuePlayer, QueuePlayer, 0);
		playing.toneIdentifier = @"<none>";
		check(QueuePlayer, QueuePlayer, 0);
		playing.toneIdentifier = @"<default>";
		resolved = @"/Library/Ringtones/Reflection-EncoreInfinitum.m4r";
		check(QueuePlayer, SystemSound, 1);
		assert([sound_for_alert(sound_class, sound, playing, nil) isEqual:@"stock"] && !created);
		playing.type = 2;
		check(QueuePlayer, QueuePlayer, 0);
		playing.type = 1;
		config.isForPreview = NO;
		check(QueuePlayer, QueuePlayer, 0);
		config.isForPreview = YES;
		resolved = nil;
		check(QueuePlayer, QueuePlayer, 1);
		playing.toneIdentifier = @"system:Rebound";
		resolved = @"/Library/Ringtones/Rebound.caf";
		check(QueuePlayer, QueuePlayer, 1);
		resolved = @"/Library/Ringtones/Other/Note.m4r";
		check(QueuePlayer, QueuePlayer, 1);
		resolved = @"/Library/Ringtones-local/Note.m4r";
		check(QueuePlayer, QueuePlayer, 1);
		resolved = nil;
		check(QueuePlayer, QueuePlayer, 1);
		playing.toneIdentifier = @"system:Arpeggio";
		resolved = @"/Library/Ringtones/Arpeggio-EncoreInfinitum.m4r";
		check(QueuePlayer, SystemSound, 1);
		assert([sound_for_alert(sound_class, sound, playing, @"other") isEqual:@"stock"] && !created);
		assert([sound_for_alert(sound_class, sound, [TestAlert new], nil) isEqual:@"stock"] && !created);
		valid_sound = YES;
		assert([sound_for_alert(sound_class, sound, playing, nil) isKindOfClass:sound_class] && created == 1);
		valid_sound = NO;
		assert([sound_for_alert(sound_class, sound, playing, nil) isEqual:@"stock"] && created == 2);
	}
	puts("Settings ringtone preview routing checks passed");
	return 0;
}
