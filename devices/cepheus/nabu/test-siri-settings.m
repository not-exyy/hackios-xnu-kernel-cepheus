// Read-only resource lookup. Do not load any executable from the phone image.
#import <Foundation/Foundation.h>
int main(int argc, const char **argv) {
 @autoreleasepool {
    if (argc!=2) return 2;
    NSString *base=[NSString stringWithUTF8String:argv[1]];
    NSBundle *bundle=[NSBundle bundleWithPath:base];
    if (![bundle.bundleIdentifier isEqualToString:@"com.apple.siri.SiriSetup"]) return 3;
    NSArray *keys=@[@"MAIN_PLACARD_VIEW_TITLE",@"MAIN_PLACARD_SUBTITLE_CLASSIC",
        @"SIRI_ENABLEMENT_ROW_TURN_ON_TITLE",@"LANGUAGE_ROW_TITLE",@"VOICE_ROW_TITLE",
        @"RESPONSE_ROW_TITLE",@"VOICE_USAGE_FOOTER",@"RESTRICT_ACCESS_ROW_TITLE",
        @"SUGGESTIONS_ROW_TITLE",@"ACCESSIBILITY_SETTINGS_BUTTON_TITLE"];
    printf("Bundle %s, preferred languages %s\n",bundle.bundleIdentifier.UTF8String,
        [[bundle.preferredLocalizations componentsJoinedByString:@","] UTF8String]);
    @autoreleasepool {
        NSString *table=@"Localizable-Settings";
        unsigned found=0;
        for (NSString *key in keys) {
            NSString *value=[bundle localizedStringForKey:key value:@"__MISSING__" table:table];
            if (value && ![value isEqualToString:@"__MISSING__"] && ![value isEqualToString:key])
                found++;
        }
        printf("%s %u/%lu\n",table.UTF8String,found,(unsigned long)keys.count);
        if (found != keys.count) return 4;
    }
 }
 return 0;
}
