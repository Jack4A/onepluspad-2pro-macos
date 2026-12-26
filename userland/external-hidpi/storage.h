// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <sys/stat.h>
#import <sys/xattr.h>
#import <fcntl.h>
#import <unistd.h>
#import <errno.h>
#import <stdio.h>
#import <stdlib.h>

// Only touch named files under administrator-controlled directories. No shell paths from EDID.
static BOOL directory(NSString *path, BOOL create) {
    const char *name=path.fileSystemRepresentation;
    if (create && mkdir(name,0755) && errno!=EEXIST) return NO;
    struct stat st;
    return !lstat(name,&st) && S_ISDIR(st.st_mode) && st.st_uid==geteuid() && !(st.st_mode&0022);
}
static const char *stamp="org.erhai.hidpi.generated";
static BOOL owned(NSString *path, struct stat st) {
    if(!S_ISREG(st.st_mode) || st.st_uid!=geteuid() || st.st_nlink!=1 || (st.st_mode&0022) ||
       st.st_size<=0 || st.st_size>16384) return NO;
    NSMutableData *bytes=[NSMutableData dataWithLength:(NSUInteger)st.st_size];
    if(getxattr(path.fileSystemRepresentation,stamp,bytes.mutableBytes,bytes.length,0,XATTR_NOFOLLOW)!=st.st_size) return NO;
    return [bytes isEqual:[NSData dataWithContentsOfFile:path]];
}
static BOOL sameLink(NSString *path, NSString *expected) {
    char link[PATH_MAX];
    ssize_t n=readlink(path.fileSystemRepresentation,link,sizeof(link));
    return n>0 && n==(ssize_t)strlen(expected.fileSystemRepresentation) &&
           !memcmp(link,expected.fileSystemRepresentation,(size_t)n);
}
// Preserve a dimensions-only system override verbatim for undo. Anything else is off limits.
static NSData *dimensions(NSString *path, struct stat st, NSDictionary *profile) {
    if(!S_ISREG(st.st_mode) || st.st_uid!=geteuid() || st.st_nlink!=1 ||
       (st.st_mode&0022) || st.st_size<1 || st.st_size>16384) return nil;
    NSDictionary *existing=[NSDictionary dictionaryWithContentsOfFile:path];
    NSData *size=existing[@"DisplayPixelDimensions"];
    if(existing.count!=3 || ![size isKindOfClass:NSData.class] || size.length!=8 ||
       ![existing[@"DisplayVendorID"] isEqual:profile[@"DisplayVendorID"]] ||
       ![existing[@"DisplayProductID"] isEqual:profile[@"DisplayProductID"]])return nil;
    return size;
}
static BOOL manage(NSDictionary *profile,NSString *root,BOOL undo,BOOL merge) {
    NSString *vendor=[NSString stringWithFormat:@"DisplayVendorID-%x",[profile[@"DisplayVendorID"] unsignedIntValue]];
    NSString *product=[NSString stringWithFormat:@"DisplayProductID-%x",[profile[@"DisplayProductID"] unsignedIntValue]];
    NSString *dir=root;
    if(!directory(root,NO))return NO;
    for(NSString *name in @[@"Contents",@"Resources",@"Overrides",vendor]) {
        dir=[dir stringByAppendingPathComponent:name];
        if(!directory(dir,!undo))return NO;
    }
    NSString *file=[dir stringByAppendingPathComponent:product];
    NSString *store=[root stringByAppendingPathComponent:@"ErhaiHiDPI"];
    if(!directory(store,!undo))return NO;
    NSString *prior=[store stringByAppendingPathComponent:[vendor stringByAppendingFormat:@"-%@.original",product]];
    NSString *target=[NSString stringWithFormat:@"/opt/erhai/share/Displays/Contents/Resources/Overrides/%@/%@",vendor,product];
    const char *dest=file.fileSystemRepresentation,*save=prior.fileSystemRepresentation;
    struct stat st;
    BOOL exists=!lstat(dest,&st);
    if(!exists && errno!=ENOENT)return NO;
    BOOL mine=exists && owned(file,st);
    if(undo) {
        if(!mine)return NO;
        if(!lstat(save,&st)) {
            if(!sameLink(prior,target) && !dimensions(prior,st,profile))return NO;
            if(renamex_np(save,dest,RENAME_SWAP))return NO;
            return !unlink(save);
        }
        return errno==ENOENT && !unlink(dest);
    }
    NSData *size=nil;
    if(mine)size=[NSDictionary dictionaryWithContentsOfFile:file][@"DisplayPixelDimensions"];
    else if(exists && merge)size=dimensions(file,st,profile);
    if(!exists) {
        struct stat original;
        if(!lstat(save,&original)) {
            size=dimensions(prior,original,profile);
            if(!size && !sameLink(prior,target))return NO;
        } else if(errno!=ENOENT)return NO;
    }
    if(size) {
        NSMutableDictionary *combined=profile.mutableCopy;
        combined[@"DisplayPixelDimensions"]=size;
        profile=combined;
    }
    if(mine && [[NSDictionary dictionaryWithContentsOfFile:file] isEqual:profile])return YES;
    if(exists && !mine && !size && (!S_ISLNK(st.st_mode) || st.st_uid!=geteuid() ||
       !sameLink(file,target) || !stat(dest,&st) || errno!=ENOENT))return NO;
    NSData *xml=[NSPropertyListSerialization dataWithPropertyList:profile format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
    if(!xml)return NO;
    NSString *tmp=[store stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
    const char *from=tmp.fileSystemRepresentation;
    int fd=open(from,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW,0600);
    if(fd<0)return NO;
    BOOL ok=write(fd,xml.bytes,xml.length)==(ssize_t)xml.length &&
            !fsetxattr(fd,stamp,xml.bytes,xml.length,0,XATTR_CREATE) && !fchmod(fd,0644) && !fsync(fd);
    close(fd);
    if(ok && exists && !mine) {
        if(renamex_np(dest,save,RENAME_EXCL))ok=NO;
        else if(renamex_np(from,dest,RENAME_EXCL)) {
            renamex_np(save,dest,RENAME_EXCL);ok=NO;
        }
    } else if(ok) ok=!renamex_np(from,dest,mine?RENAME_SWAP:RENAME_EXCL);
    unlink(from);
    if(ok)printf("Published %s\n",dest);
    return ok && [[NSData dataWithContentsOfFile:file] isEqual:xml];
}
