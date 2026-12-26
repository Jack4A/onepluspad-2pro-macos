// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "live.h"
#import <xpc/xpc.h>
#import <fcntl.h>
#import <stdio.h>
#import <stdlib.h>

static BOOL directory(NSString *path) {
    const char *name = path.fileSystemRepresentation;
    struct stat st;
    if (mkdir(name, 0755) && errno != EEXIST) return NO;
    return !lstat(name, &st) && S_ISDIR(st.st_mode) && !st.st_uid && !(st.st_mode & 0022);
}

// Only root-owned regular files with an intact stamp may be refreshed. Stage the
// replacement in a root-owned directory on the same filesystem as the destination.
static BOOL publish(NSString *root, NSDictionary *p) {
    NSString *rel = relativePath(p);
    NSString *reserved = [@"/opt/erhai/share/Displays" stringByAppendingPathComponent:rel];
    struct stat st;
    if (!lstat(reserved.fileSystemRepresentation, &st) || errno != ENOENT || !directory(root)) return NO;
    NSString *dir = root;
    for (NSString *name in rel.stringByDeletingLastPathComponent.pathComponents) {
        dir = [dir stringByAppendingPathComponent:name];
        if (!directory(dir)) return NO;
    }
    NSString *path = [root stringByAppendingPathComponent:rel];
    NSDictionary *saved = nil;
    CacheState state = cacheState(path, p, &saved);
    if (state != Missing && state != Stale) return NO;
    NSMutableDictionary *combined = saved ? saved.mutableCopy : [NSMutableDictionary dictionary];
    [combined addEntriesFromDictionary:p];
    NSData *xml = [NSPropertyListSerialization dataWithPropertyList:combined format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
    if (!xml || xml.length > 16384) return NO;
    NSString *temp = [dir stringByAppendingPathComponent:[@"." stringByAppendingString:NSUUID.UUID.UUIDString]];
    const char *from = temp.fileSystemRepresentation;
    int fd = open(from, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return NO;
    BOOL ok = write(fd, xml.bytes, xml.length) == (ssize_t)xml.length &&
              !fsetxattr(fd, STAMP, xml.bytes, xml.length, 0, XATTR_CREATE) && !fchmod(fd, 0644) && !fsync(fd);
    close(fd);
    if (ok) ok = !renamex_np(from, path.fileSystemRepresentation, state == Missing ? RENAME_EXCL : RENAME_SWAP);
    unlink(from);
    return ok && cacheState(path, p, NULL) == Current;
}

int main(void) {
    if (geteuid()) return 1;
    umask(022);
    xpc_set_event_stream_handler("com.apple.notifyd.matching", dispatch_get_main_queue(), ^(xpc_object_t event) {
        (void)event;
        @autoreleasepool {
            NSString *a = nil, *b = nil;
            NSDictionary *p = live(&a);
            if (p && [p isEqual:live(&b)] && [a isEqual:b] && publish(@"/Library/Displays", p)) notify_post(READY);
        }
        exit(0);
    });
    dispatch_main();
}
