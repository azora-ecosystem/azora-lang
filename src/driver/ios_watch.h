// Development app entry point. The simulator and a provisioned device use
// the same file protocol since a launched UIKit app need not have stdin.
#pragma once

namespace azora::WatchHosts {

inline constexpr const char* ios = R"OBJC(
#import <UIKit/UIKit.h>

static char* next_patch(const char* prefix) {
    static unsigned long long sequence;
    char* marker = NULL;
    if (asprintf(&marker, "%s-%llu.ready", prefix, ++sequence) < 0) return NULL;
    for (;;) {
        FILE* file = fopen(marker, "r");
        if (file) {
            unsigned long long id;
            char end;
            int fields = fscanf(file, "%llu%c", &id, &end);
            fclose(file);
            // A transfer can become visible before its final write.
            if (fields == 2 && end == '\n') {
                unlink(marker);
                free(marker);
                char* image = NULL;
                if (!id || asprintf(&image, "%s-%llu.patch", prefix, id) < 0) return NULL;
                return image;
            }
        }
        usleep(50000);
    }
}

static int program_argc;
static char** program_argv;

@interface AzoraWatchDelegate : UIResponder <UIApplicationDelegate>
@property(strong, nonatomic) UIWindow* window;
@end
@implementation AzoraWatchDelegate
- (BOOL)application:(UIApplication*)app didFinishLaunchingWithOptions:(NSDictionary*)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController* controller = [UIViewController new];
    UILabel* label = [UILabel new];
    label.text = @"Azora · LLVM";
    label.textAlignment = NSTextAlignmentCenter;
    label.backgroundColor = UIColor.systemBackgroundColor;
    controller.view = label;
    self.window.rootViewController = controller;
    [self.window makeKeyAndVisible];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            exit(run_program(program_argc, program_argv));
        }
    });
    return YES;
}
@end

int main(int argc, char** argv) {
    @autoreleasepool {
        if (argc < 2) return 1;
        NSString* session = [NSString stringWithUTF8String:argv[1]];
        if (![[NSUUID alloc] initWithUUIDString:session]) return 1;
        NSString* prefix = [NSTemporaryDirectory() stringByAppendingPathComponent:session];
        program_argc = argc;
        program_argv = calloc(argc + 1, sizeof(char*));
        if (!program_argv) return 1;
        for (int i = 0; i < argc; ++i) program_argv[i] = argv[i];
        program_argv[1] = strdup(prefix.fileSystemRepresentation);
        if (!program_argv[1]) return 1;
        return UIApplicationMain(1, argv, nil, NSStringFromClass(AzoraWatchDelegate.class));
    }
}
)OBJC";

}  // namespace azora::WatchHosts
