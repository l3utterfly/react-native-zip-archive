//
//  RNZipArchive.mm
//  RNZipArchive
//
//  Created by Perry Poon on 8/26/15.
//  Copyright (c) 2015 Perry Poon. All rights reserved.
//

#import "RNZipArchive.h"
#import <zlib.h>

#if __has_include(<React/RCTEventDispatcher.h>)
#import <React/RCTEventDispatcher.h>
#else
#import "RCTBridge.h"
#import "RCTEventDispatcher.h"
#endif

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#pragma mark - Layla: zipSources planner (patches/react-native-zip-archive+9.0.2.patch)

// Streams several files/directories into one archive, so callers need not copy them into
// a staging folder first. Semantics match index.d.ts `ZipSource`, Android and the Windows
// engine: implied, de-duplicated parent directories; duplicate files fail; symbolic links
// are followed, but a directory link back to one of its ancestors fails.

static NSString *RNZACanonicalPath(NSString *path) {
  char resolved[PATH_MAX];
  if (realpath(path.fileSystemRepresentation, resolved) == NULL) return nil;
  return [[NSFileManager defaultManager] stringWithFileSystemRepresentation:resolved length:strlen(resolved)];
}

// Backslashes would become separators when the archive is restored on Windows.
static BOOL RNZAValidComponent(NSString *component) {
  return component.length > 0 && ![component isEqualToString:@"."] && ![component isEqualToString:@".."] &&
         [component rangeOfString:@"\\"].location == NSNotFound &&
         [component rangeOfString:[NSString stringWithFormat:@"%C", (unichar)0]].location == NSNotFound;
}

static BOOL RNZAValidName(NSString *name) {
  if ([name hasPrefix:@"/"] || [name hasSuffix:@"/"]) return NO;
  for (NSString *component in [name componentsSeparatedByString:@"/"]) {
    if (!RNZAValidComponent(component)) return NO;
  }
  return YES;
}

// What unzip and zipSources are doing; the same fields as Android's ZipProgress and the Windows
// engine's Update. Passes on at most one report per 100 ms, plus the switch from scanning and the
// final 100 %: callers report every entry, and each event crosses to JS.
typedef void (^RNZAProgressSink)(double fraction, NSString *entry, BOOL scanning, unsigned long long count);

@interface RNZAProgressThrottle : NSObject
- (instancetype)initWithSink:(RNZAProgressSink)sink;
// fraction: share of the work done, 0..1 (0 while scanning). entry: '/'-separated archive name being
// processed, or just found while scanning; @"" for none. count: entries found so far while
// scanning, the final count afterwards.
- (void)update:(double)fraction entry:(NSString *)entry scanning:(BOOL)scanning count:(unsigned long long)count;
@end

@implementation RNZAProgressThrottle {
  RNZAProgressSink _sink;
  CFAbsoluteTime _last;
  BOOL _emitted, _lastScanning, _finished;
}

- (instancetype)initWithSink:(RNZAProgressSink)sink {
  if ((self = [super init])) _sink = [sink copy];
  return self;
}

- (void)update:(double)fraction entry:(NSString *)entry scanning:(BOOL)scanning count:(unsigned long long)count {
  const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
  const BOOL complete = fraction >= 1 && !scanning;
  if (_finished || (_emitted && scanning == _lastScanning && !complete && now - _last < 0.1)) return;
  _last = now;
  _emitted = YES;
  _lastScanning = scanning;
  _finished = complete;
  _sink(fraction, entry ?: @"", scanning, count);
}
@end

// Below 1 until the operation really ends, so only the final report counts as complete.
static double RNZAFraction(unsigned long long done, unsigned long long total) {
  return total ? MIN(0.999, (double)done / (double)total) : 0;
}

@interface RNZASourcePlanner : NSObject
@property (nonatomic, readonly) NSMutableArray<NSString *> *names; // archive entry names, in write order
@property (nonatomic, readonly) NSMutableArray *paths;             // file path, or NSNull for a directory
@property (nonatomic, readonly) unsigned long long total;
// Hears every entry found (scanning); nil for none.
@property (nonatomic, strong) RNZAProgressThrottle *progress;
- (instancetype)initWithDestination:(NSString *)destination;
- (BOOL)addSource:(id)source error:(NSString **)error;
@end

@implementation RNZASourcePlanner {
  NSMutableDictionary<NSString *, NSNumber *> *_kinds; // name -> @YES directory, @NO file
  NSString *_destination;
}

- (instancetype)initWithDestination:(NSString *)destination {
  if ((self = [super init])) {
    _names = [NSMutableArray array];
    _paths = [NSMutableArray array];
    _kinds = [NSMutableDictionary dictionary];
    NSString *parent = destination.stringByDeletingLastPathComponent;
    _destination = [(RNZACanonicalPath(parent) ?: parent) stringByAppendingPathComponent:destination.lastPathComponent];
  }
  return self;
}

- (BOOL)addDirectory:(NSString *)name error:(NSString **)error {
  if (name.length == 0) return YES;
  NSNumber *kind = _kinds[name];
  if (kind) {
    if (kind.boolValue) return YES;
    *error = [@"ZIP entry is both a file and a directory: " stringByAppendingString:name];
    return NO;
  }
  if (![self addParents:name error:error]) return NO;
  _kinds[name] = @YES;
  [_names addObject:name];
  [_paths addObject:[NSNull null]];
  [_progress update:0 entry:name scanning:YES count:_names.count];
  return YES;
}

- (BOOL)addParents:(NSString *)name error:(NSString **)error {
  NSArray<NSString *> *parts = [name componentsSeparatedByString:@"/"];
  NSMutableString *prefix = [NSMutableString string];
  for (NSUInteger i = 0; i + 1 < parts.count; i++) {
    if (i) [prefix appendString:@"/"];
    [prefix appendString:parts[i]];
    if (![self addDirectory:[prefix copy] error:error]) return NO;
  }
  return YES;
}

- (BOOL)addFile:(NSString *)name path:(NSString *)path size:(unsigned long long)size error:(NSString **)error {
  if (![self addParents:name error:error]) return NO;
  if (_kinds[name]) {
    *error = [@"Duplicate ZIP entry: " stringByAppendingString:name];
    return NO;
  }
  _kinds[name] = @NO;
  [_names addObject:name];
  [_paths addObject:path];
  _total += size;
  [_progress update:0 entry:name scanning:YES count:_names.count];
  return YES;
}

static BOOL RNZAMatches(NSArray<NSString *> *suffixes, NSString *name) {
  if (!suffixes) return YES;
  for (NSString *suffix in suffixes) {
    if (suffix.length == 0 || [name hasSuffix:suffix]) return YES;
  }
  return NO;
}

- (BOOL)addSource:(id)source error:(NSString **)error {
  *error = @"Each ZIP source needs name, path (string|null), recursive and suffixes (string[]|null)";
  if (![source isKindOfClass:[NSDictionary class]]) return NO;
  id name = source[@"name"], path = source[@"path"], recursive = source[@"recursive"], suffixes = source[@"suffixes"];
  if (path == [NSNull null]) path = nil;
  if (suffixes == [NSNull null]) suffixes = nil;
  if (![name isKindOfClass:[NSString class]] || (path && ![path isKindOfClass:[NSString class]]) ||
      ![recursive isKindOfClass:[NSNumber class]] || (suffixes && ![suffixes isKindOfClass:[NSArray class]])) {
    return NO;
  }
  for (id suffix in suffixes) {
    if (![suffix isKindOfClass:[NSString class]]) return NO;
  }
  *error = nil;
  if ([name length] > 0 && !RNZAValidName(name)) {
    *error = [@"Invalid ZIP entry name: " stringByAppendingString:name];
    return NO;
  }
  if (!path) {
    if ([name length] == 0) {
      *error = @"An empty ZIP directory needs a name";
      return NO;
    }
    return [self addDirectory:name error:error];
  }
  NSString *resolved = RNZACanonicalPath(path);
  struct stat info;
  if (!resolved || stat(resolved.fileSystemRepresentation, &info) != 0) {
    *error = [@"ZIP source does not exist: " stringByAppendingString:path];
    return NO;
  }
  if (S_ISDIR(info.st_mode)) {
    if (![self addDirectory:name error:error]) return NO;
    NSMutableArray<NSString *> *ancestors = [NSMutableArray arrayWithObject:resolved];
    return [self walk:resolved prefix:name recursive:[recursive boolValue] suffixes:suffixes ancestors:ancestors error:error];
  }
  if (!S_ISREG(info.st_mode)) {
    *error = [@"Unsupported ZIP source: " stringByAppendingString:path];
    return NO;
  }
  if ([name length] == 0) {
    *error = @"A ZIP file source needs a name";
    return NO;
  }
  if ([resolved isEqualToString:_destination]) {
    *error = @"ZIP destination must not be one of its sources";
    return NO;
  }
  return [self addFile:name path:resolved size:(unsigned long long)info.st_size error:error];
}

// `directory` is canonical (the last ancestor), so children that are not links are too.
- (BOOL)walk:(NSString *)directory
      prefix:(NSString *)prefix
   recursive:(BOOL)recursive
    suffixes:(NSArray<NSString *> *)suffixes
   ancestors:(NSMutableArray<NSString *> *)ancestors
       error:(NSString **)error {
  if ([_destination isEqualToString:directory] || [_destination hasPrefix:[directory stringByAppendingString:@"/"]]) {
    *error = @"ZIP destination must be outside the source folder";
    return NO;
  }
  NSError *listError = nil;
  NSArray<NSString *> *children = [[[NSFileManager defaultManager] contentsOfDirectoryAtPath:directory error:&listError]
      sortedArrayUsingSelector:@selector(compare:)];
  if (!children) {
    *error = [NSString stringWithFormat:@"Cannot list %@: %@", directory, listError.localizedDescription];
    return NO;
  }
  for (NSString *child in children) {
    if (!RNZAValidComponent(child)) {
      *error = [@"Invalid ZIP entry name: " stringByAppendingString:child];
      return NO;
    }
    NSString *entry = prefix.length ? [NSString stringWithFormat:@"%@/%@", prefix, child] : child;
    NSString *path = [directory stringByAppendingPathComponent:child];
    struct stat info;
    if (lstat(path.fileSystemRepresentation, &info) != 0) {
      *error = [@"Cannot inspect ZIP source entry: " stringByAppendingString:path];
      return NO;
    }
    if (S_ISLNK(info.st_mode)) {
      NSString *target = RNZACanonicalPath(path);
      if (!target || stat(target.fileSystemRepresentation, &info) != 0) {
        *error = [@"Broken link in ZIP source: " stringByAppendingString:path];
        return NO;
      }
      path = target;
    }
    if (S_ISDIR(info.st_mode)) {
      if (!recursive) continue;
      if ([ancestors containsObject:path]) {
        *error = [@"Link loop in ZIP source: " stringByAppendingString:[directory stringByAppendingPathComponent:child]];
        return NO;
      }
      if (![self addDirectory:entry error:error]) return NO;
      [ancestors addObject:path];
      BOOL ok = [self walk:path prefix:entry recursive:recursive suffixes:suffixes ancestors:ancestors error:error];
      [ancestors removeLastObject];
      if (!ok) return NO;
    } else if (S_ISREG(info.st_mode)) {
      if (RNZAMatches(suffixes, child) &&
          ![self addFile:entry path:path size:(unsigned long long)info.st_size error:error]) {
        return NO;
      }
    } else {
      *error = [@"Unsupported ZIP source entry: " stringByAppendingString:path];
      return NO;
    }
  }
  return YES;
}

@end

@implementation RNZipArchive
{
  bool hasListeners;
}

RCT_EXPORT_MODULE()

#ifdef RCT_NEW_ARCH_ENABLED
- (std::shared_ptr<facebook::react::TurboModule>)getTurboModule:
    (const facebook::react::ObjCTurboModule::InitParams &)params
{
  return std::make_shared<facebook::react::NativeZipArchiveSpecJSI>(params);
}
#endif

// Will be called when this module's first listener is added.
-(void)startObserving {
    hasListeners = YES;
    // Set up any upstream listeners or background tasks as necessary
}

// Will be called when this module's last listener is removed, or on dealloc.
-(void)stopObserving {
    hasListeners = NO;
    // Remove upstream listeners, stop unnecessary background tasks
}

- (NSArray<NSString *> *)supportedEvents
{
  return @[@"zipArchiveProgressEvent"];
}

- (void)isPasswordProtected:(NSString *)file
                   resolve:(RCTPromiseResolveBlock)resolve
                    reject:(RCTPromiseRejectBlock)reject {
    BOOL isPasswordProtected = [SSZipArchive isFilePasswordProtectedAtPath:file];
    resolve([NSNumber numberWithBool:isPasswordProtected]);
}

- (void)unzip:(NSString *)from
destinationPath:(NSString *)destinationPath
      charset:(NSString *)charset
     resolve:(RCTPromiseResolveBlock)resolve
      reject:(RCTPromiseRejectBlock)reject {
    [self unzipFile:from destinationPath:destinationPath password:nil resolve:resolve reject:reject];
}

- (void)unzipWithPassword:(NSString *)from
        destinationPath:(NSString *)destinationPath
               password:(NSString *)password
               resolve:(RCTPromiseResolveBlock)resolve
                reject:(RCTPromiseRejectBlock)reject {
    [self unzipFile:from destinationPath:destinationPath password:password resolve:resolve reject:reject];
}

- (void)unzipFile:(NSString *)from
destinationPath:(NSString *)destinationPath
      password:(NSString *)password
      resolve:(RCTPromiseResolveBlock)resolve
       reject:(RCTPromiseRejectBlock)reject {
    self.progress = 0.0;
    self.processedFilePath = @"";
    // Layla: entry names, scanning while the directory is read, throttled (was one event per entry).
    RNZAProgressThrottle *progress = [self progressFor:from];
    [progress update:0 entry:@"" scanning:YES count:0];

    NSError *error = nil;

    // Total uncompressed size, used for byte-weighted progress. If it can't be
    // determined, fall back to per-entry progress (entryNumber / total).
    NSNumber *payloadSize = [SSZipArchive payloadSizeForArchiveAtPath:from error:nil];
    unsigned long long totalSize = payloadSize ? [payloadSize unsignedLongLongValue] : 0;

    __block unsigned long long extractedBytes = 0;
    __block unsigned long long entryCount = 0;
    __weak RNZipArchive *weakSelf = self;

    BOOL success = [SSZipArchive unzipFileAtPath:from
                                  toDestination:destinationPath
                             preserveAttributes:NO
                                      overwrite:YES
                                 nestedZipLevel:0
                                       password:password
                                          error:&error
                                       delegate:nil
                                progressHandler:^(NSString *entry, unz_file_info zipInfo, long entryNumber, long total) {
                                    RNZipArchive *strongSelf = weakSelf;
                                    if (strongSelf == nil) {
                                        return;
                                    }
                                    strongSelf.processedFilePath = entry;
                                    // Bytes of the entries before this one.
                                    entryCount = (unsigned long long)total;
                                    const double fraction = totalSize > 0 ? RNZAFraction(extractedBytes, totalSize)
                                                                          : RNZAFraction(entryNumber, total);
                                    [progress update:fraction entry:entry scanning:NO count:total];
                                    extractedBytes += zipInfo.uncompressed_size;
                                }
                              completionHandler:nil];

    self.progress = 1.0;
    [progress update:1 entry:@"" scanning:NO count:entryCount]; // force 100%

    if (success) {
        resolve(destinationPath);
    } else {
        NSString *errorMessage = error ? [error localizedDescription] : @"unable to unzip";
        reject(@"unzip_error", errorMessage, error);
    }
}

- (void)zipFolder:(NSString *)from
  destinationPath:(NSString *)destinationPath
 compressionLevel:(double)compressionLevel
         resolve:(RCTPromiseResolveBlock)resolve
          reject:(RCTPromiseRejectBlock)reject {
    self.progress = 0.0;
    self.processedFilePath = @"";
    [self zipArchiveProgressEvent:0 total:1]; // force 0%

    BOOL success;
    [self setProgressHandler];

    success = [SSZipArchive createZipFileAtPath:destinationPath
                        withContentsOfDirectory:from
                            keepParentDirectory:NO
                               compressionLevel:compressionLevel
                                       password:nil
                                            AES:NO
                                progressHandler:self.progressHandler];

    self.progress = 1.0;
    [self zipArchiveProgressEvent:1 total:1]; // force 100%

    if (success) {
        resolve(destinationPath);
    } else {
        NSError *error = nil;
        reject(@"zip_error", @"unable to zip", error);
    }
}

// Expands `paths` into (full path, entry name) pairs. Files keep their base
// name; directory contents are added recursively with entry names relative to
// the listed directory (e.g. "a.txt", "sub/b.txt"), matching Android's
// zip(string[]) behavior (#339). Directory entries themselves are not written.
// Returns nil if any path does not exist.
- (NSArray<NSArray<NSString *> *> *)expandedZipEntries:(NSArray<NSString *> *)paths {
    NSFileManager *fileManager = [[NSFileManager alloc] init];
    NSMutableArray<NSArray<NSString *> *> *entries = [NSMutableArray array];
    for (NSString *path in paths) {
        BOOL isDirectory = NO;
        if (![fileManager fileExistsAtPath:path isDirectory:&isDirectory]) {
            return nil;
        }
        if (!isDirectory) {
            [entries addObject:@[path, path.lastPathComponent]];
            continue;
        }
        NSDirectoryEnumerator *enumerator = [fileManager enumeratorAtPath:path];
        NSString *relativePath;
        while ((relativePath = [enumerator nextObject])) {
            NSString *fullPath = [path stringByAppendingPathComponent:relativePath];
            BOOL childIsDirectory = NO;
            [fileManager fileExistsAtPath:fullPath isDirectory:&childIsDirectory];
            if (childIsDirectory) {
                continue;
            }
            [entries addObject:@[fullPath, relativePath]];
        }
    }
    return entries;
}

- (BOOL)writeZipEntriesToPath:(NSString *)destinationPath
                        paths:(NSArray<NSString *> *)paths
             compressionLevel:(int)compressionLevel
                     password:(NSString *)password
                          AES:(BOOL)aes {
    NSArray<NSArray<NSString *> *> *entries = [self expandedZipEntries:paths];
    if (entries == nil) {
        return NO;
    }
    SSZipArchive *zipArchive = [[SSZipArchive alloc] initWithPath:destinationPath];
    BOOL success = [zipArchive open];
    if (success) {
        NSUInteger total = entries.count, complete = 0;
        for (NSArray<NSString *> *entry in entries) {
            success &= [zipArchive writeFileAtPath:entry[0] withFileName:entry[1] compressionLevel:compressionLevel password:password AES:aes];
            if (self.progressHandler) {
                complete++;
                self.progressHandler(complete, total);
            }
        }
        success &= [zipArchive close];
    }
    return success;
}

- (void)zipFiles:(NSArray<NSString *> *)from
 destinationPath:(NSString *)destinationPath
compressionLevel:(double)compressionLevel
        resolve:(RCTPromiseResolveBlock)resolve
         reject:(RCTPromiseRejectBlock)reject {
    self.progress = 0.0;
    self.processedFilePath = @"";
    [self zipArchiveProgressEvent:0 total:1]; // force 0%

    BOOL success;
    [self setProgressHandler];

    success = [self writeZipEntriesToPath:destinationPath paths:from compressionLevel:Z_DEFAULT_COMPRESSION password:nil AES:NO];

    self.progress = 1.0;
    [self zipArchiveProgressEvent:1 total:1]; // force 100%

    if (success) {
        resolve(destinationPath);
    } else {
        NSError *error = nil;
        reject(@"zip_error", @"unable to zip", error);
    }
}

- (void)zipFolderWithPassword:(NSString *)from
              destinationPath:(NSString *)destinationPath
                     password:(NSString *)password
               encryptionType:(NSString *)encryptionType
             compressionLevel:(double)compressionLevel
                      resolve:(RCTPromiseResolveBlock)resolve
                       reject:(RCTPromiseRejectBlock)reject {
    self.progress = 0.0;
    self.processedFilePath = @"";
    [self zipArchiveProgressEvent:0 total:1]; // force 0%

    BOOL success;
    [self setProgressHandler];
    BOOL useAES = encryptionType && [encryptionType length] > 0 && ![encryptionType isEqualToString:@"STANDARD"];
    success = [SSZipArchive createZipFileAtPath:destinationPath
                        withContentsOfDirectory:from
                            keepParentDirectory:NO
                               compressionLevel:compressionLevel
                                       password:password
                                            AES:useAES
                                progressHandler:self.progressHandler];

    self.progress = 1.0;
    [self zipArchiveProgressEvent:1 total:1]; // force 100%

    if (success) {
        resolve(destinationPath);
    } else {
        NSError *error = nil;
        reject(@"zip_error", @"unable to zip", error);
    }
}

- (void)zipFilesWithPassword:(NSArray<NSString *> *)from
             destinationPath:(NSString *)destinationPath
                    password:(NSString *)password
              encryptionType:(NSString *)encryptionType
            compressionLevel:(double)compressionLevel
                     resolve:(RCTPromiseResolveBlock)resolve
                      reject:(RCTPromiseRejectBlock)reject {
    self.progress = 0.0;
    self.processedFilePath = @"";
    [self zipArchiveProgressEvent:0 total:1]; // force 0%

    BOOL success;
    [self setProgressHandler];
    // Note: entries are written with AES:YES, matching the previous behavior of
    // createZipFileAtPath:withFilesAtPaths: (which routes through AES:YES writes)
    success = [self writeZipEntriesToPath:destinationPath paths:from compressionLevel:Z_DEFAULT_COMPRESSION password:password AES:YES];

    self.progress = 1.0;
    [self zipArchiveProgressEvent:1 total:1]; // force 100%

    if (success) {
        resolve(destinationPath);
    } else {
        NSError *error = nil;
        reject(@"zip_error", @"unable to zip", error);
    }
}

- (void)zipSources:(NSArray *)sources
   destinationPath:(NSString *)destinationPath
  compressionLevel:(double)compressionLevel
           resolve:(RCTPromiseResolveBlock)resolve
            reject:(RCTPromiseRejectBlock)reject {
    self.progress = 0.0;
    self.processedFilePath = @"";
    RNZAProgressThrottle *progress = [self progressFor:destinationPath];
    [progress update:0 entry:@"" scanning:YES count:0];

    if (compressionLevel != -1 && (compressionLevel < 0 || compressionLevel > 9 || compressionLevel != floor(compressionLevel))) {
        reject(@"zip_error", @"Compression level must be -1 or 0..9", nil);
        return;
    }
    RNZASourcePlanner *planner = [[RNZASourcePlanner alloc] initWithDestination:destinationPath];
    planner.progress = progress;
    NSString *message = nil;
    for (id source in sources) {
        if (![planner addSource:source error:&message]) {
            reject(@"zip_error", message, nil);
            return;
        }
    }

    NSString *directory = destinationPath.stringByDeletingLastPathComponent;
    NSError *error = nil;
    if (![[NSFileManager defaultManager] createDirectoryAtPath:directory withIntermediateDirectories:YES attributes:nil error:&error]) {
        reject(@"zip_error", error.localizedDescription, error);
        return;
    }
    NSString *temporary = [directory stringByAppendingPathComponent:
                           [NSString stringWithFormat:@".layla-zip-%@.tmp", [NSUUID UUID].UUIDString]];
    SSZipArchive *archive = [[SSZipArchive alloc] initWithPath:temporary];
    BOOL success = [archive open];
    if (!success) message = @"Cannot create ZIP archive";
    const int level = compressionLevel == -1 ? Z_DEFAULT_COMPRESSION : (int)compressionLevel;
    const NSUInteger count = planner.names.count;
    for (NSUInteger i = 0; success && i < count; i++) {
        NSString *name = planner.names[i];
        id path = planner.paths[i];
        [progress update:RNZAFraction(i, count) entry:name scanning:NO count:count];
        if (path == [NSNull null]) {
            success = [archive writeFolderAtPath:directory withFolderName:name withPassword:nil];
        } else {
            success = [archive writeFileAtPath:path withFileName:name compressionLevel:level password:nil AES:NO];
        }
        if (!success) message = [@"Cannot add to ZIP archive: " stringByAppendingString:name];
    }
    if (archive && ![archive close] && success) {
        success = NO;
        message = @"Cannot finish ZIP archive";
    }
    // rename(2) replaces an existing destination atomically.
    if (success && rename(temporary.fileSystemRepresentation, destinationPath.fileSystemRepresentation) != 0) {
        success = NO;
        message = [NSString stringWithFormat:@"Cannot replace %@: %s", destinationPath, strerror(errno)];
    }
    if (!success) {
        [[NSFileManager defaultManager] removeItemAtPath:temporary error:nil];
        reject(@"zip_error", message, nil);
        return;
    }
    self.progress = 1.0;
    [progress update:1 entry:@"" scanning:NO count:count]; // force 100%
    resolve(destinationPath);
}

- (void)getUncompressedSize:(NSString *)path
                    charset:(NSString *)charset
                   resolve:(RCTPromiseResolveBlock)resolve
                    reject:(RCTPromiseRejectBlock)reject {
    NSError *error = nil;
    NSNumber *wantedFileSize = [SSZipArchive payloadSizeForArchiveAtPath:path error:&error];

    if (error == nil) {
        resolve(wantedFileSize);
    } else {
        resolve(@-1);
    }
}

- (void)unzipAssets:(NSString *)source
             target:(NSString *)target
            resolve:(RCTPromiseResolveBlock)resolve
             reject:(RCTPromiseRejectBlock)reject {
    // iOS doesn't have assets like Android, return error
    NSError *error = [NSError errorWithDomain:@"RNZipArchive" code:-1 userInfo:@{NSLocalizedDescriptionKey: @"unzipAssets is not supported on iOS"}];
    reject(@"unzip_assets_not_supported", @"unzipAssets is not supported on iOS", error);
}

- (void)addListener:(NSString *)eventName {
    [super addListener:eventName];
}

- (void)removeListeners:(double)count {
    [super removeListeners:count];
}

- (dispatch_queue_t)methodQueue {
    static dispatch_queue_t queue;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        queue = dispatch_queue_create("com.mockingbot.ReactNative.ZipArchiveQueue", DISPATCH_QUEUE_SERIAL);
    });
    return queue;
}

- (void)zipArchiveProgressEvent:(unsigned long long)loaded total:(unsigned long long)total  {
    self.progress = (float)loaded / (float)total;
    [self dispatchProgessEvent:self.progress processedFilePath:self.processedFilePath];
}

- (void)setProgressHandler {
    __weak RNZipArchive *weakSelf = self;
    self.progressHandler = ^(NSUInteger entryNumber, NSUInteger total) {
        [weakSelf zipArchiveProgressEvent:entryNumber total:total];
    };
}

// Layla: events for `archive` with the fields Android and Windows send (see RNZAProgressThrottle).
// filePath keeps its upstream iOS meaning: the entry being processed.
- (RNZAProgressThrottle *)progressFor:(NSString *)archive {
    __weak RNZipArchive *weakSelf = self;
    return [[RNZAProgressThrottle alloc] initWithSink:^(double fraction, NSString *entry, BOOL scanning, unsigned long long count) {
        RNZipArchive *strongSelf = weakSelf;
        if (!strongSelf || !strongSelf->hasListeners) return;
        strongSelf.progress = (float)fraction;
        [strongSelf sendEventWithName:@"zipArchiveProgressEvent" body:@{
            @"progress": @(fraction), @"filePath": entry, @"archive": archive ?: @"", @"entry": entry,
            @"scanning": @(scanning), @"entries": @(count)}];
    }];
}

- (void)dispatchProgessEvent:(float)progress processedFilePath:(NSString *)processedFilePath {
    if (hasListeners) {
        [self sendEventWithName:@"zipArchiveProgressEvent" body:@{@"progress": @(progress), @"filePath": processedFilePath}];
    }
}

@end
