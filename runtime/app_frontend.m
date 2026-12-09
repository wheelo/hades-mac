/* Hades II — M0 loader front end.
 *
 * Runs the native loader over the modules in Contents/Resources/rewritten/v0 with --load-only,
 * captures its report, and shows it in a window. Nothing is drawn by the game yet: this app
 * exists so the packaged binary exercises the real, verified loader on the player's own dump.
 *
 * The loader itself is unchanged; this file only chooses the module folder and displays output.
 */
#import <Cocoa/Cocoa.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int hades_loader_main(int argc, char **argv);

@interface HadesM0App : NSObject <NSApplicationDelegate>
@property (strong) NSWindow *window;
@end

static NSString *CapturePath(void) {
    NSString *dir = [NSSearchPathForDirectoriesInDomains(NSLibraryDirectory, NSUserDomainMask, YES) firstObject];
    dir = [dir stringByAppendingPathComponent:@"Logs/Hades II"];
    [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:NULL];
    return [dir stringByAppendingPathComponent:@"m0-loader.log"];
}

@implementation HadesM0App

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    NSString *logPath = CapturePath();
    NSString *resources = [[NSBundle mainBundle] resourcePath];
    NSString *modules = [resources stringByAppendingPathComponent:@"rewritten/v0"];

    char folder[PATH_MAX];
    strlcpy(folder, modules.fileSystemRepresentation, sizeof folder);

    // Capture everything the loader prints; the window shows it verbatim.
    fflush(stdout);
    fflush(stderr);
    int savedOut = dup(STDOUT_FILENO), savedErr = dup(STDERR_FILENO);
    FILE *capture = freopen(logPath.fileSystemRepresentation, "w", stdout);
    (void)capture;
    dup2(STDOUT_FILENO, STDERR_FILENO);

    char *argv[] = {(char *)"Hades II", folder, (char *)"--load-only", NULL};
    int status = hades_loader_main(3, argv);
    fflush(stdout);
    fflush(stderr);
    dup2(savedOut, STDOUT_FILENO);
    dup2(savedErr, STDERR_FILENO);
    close(savedOut);
    close(savedErr);

    NSString *report = [NSString stringWithContentsOfFile:logPath encoding:NSUTF8StringEncoding error:NULL];
    if (report.length == 0) report = @"(the loader produced no output)";

    NSString *headline = [NSString stringWithFormat:@"Hades II — native loader, M0 (status %d)", status];
    NSString *summary = [NSString stringWithFormat:
        @"%@\n\nThis is the loader milestone, not the game: the three rewritten modules were mapped, "
        @"relocated and their imports resolved. Rendering (NVN on Metal) and services are next.\n"
        @"Log: %@\n\n", headline, logPath];

    NSRect frame = NSMakeRect(0, 0, 900, 620);
    self.window = [[NSWindow alloc] initWithContentRect:frame
                                             styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                        NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable)
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
    self.window.title = headline;

    NSScrollView *scroll = [[NSScrollView alloc] initWithFrame:frame];
    scroll.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    scroll.hasVerticalScroller = YES;
    scroll.borderType = NSNoBorder;

    NSTextView *text = [[NSTextView alloc] initWithFrame:frame];
    text.editable = NO;
    text.selectable = YES;
    text.font = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];
    text.string = [summary stringByAppendingString:report];
    text.autoresizingMask = NSViewWidthSizable;
    text.textContainerInset = NSMakeSize(10, 10);
    scroll.documentView = text;

    self.window.contentView = scroll;
    [self.window center];
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender {
    (void)sender;
    return YES;
}

@end

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        HadesM0App *delegate = [HadesM0App new];
        app.delegate = delegate;
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        // A minimal menu so ⌘Q works when launched from Finder.
        NSMenu *menubar = [NSMenu new];
        NSMenuItem *appItem = [NSMenuItem new];
        [menubar addItem:appItem];
        [app setMainMenu:menubar];
        NSMenu *menu = [NSMenu new];
        [menu addItemWithTitle:@"Quit Hades II" action:@selector(terminate:) keyEquivalent:@"q"];
        appItem.submenu = menu;
        [app run];
    }
    return 0;
}
