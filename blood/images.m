// ImageIO and URLSession adapter. Blood owns resource policy and retry state transitions.
#import <ImageIO/ImageIO.h>

extern void fullbleed_image_finished(NSString *,NSImage *);
extern bool fullbleed_accept_image(NSURLResponse *);
extern void fullbleed_receive_image(NSMutableData *,NSURLSessionDataTask *,NSData *);
extern NSImage *fullbleed_decode_picture(NSData *);
extern bool fullbleed_image_redirect(NSURL *);
NSDictionary *fullbleed_thumbnail_options(Key size){
    return @{(__bridge NSString *)kCGImageSourceCreateThumbnailFromImageAlways:@YES,
        (__bridge NSString *)kCGImageSourceThumbnailMaxPixelSize:@(size),
        (__bridge NSString *)kCGImageSourceCreateThumbnailWithTransform:@YES};
}
@interface ImageRequest:NSObject<NSURLSessionDataDelegate>
@property NSString *key;
@property NSMutableData *bytes;
@end
@implementation ImageRequest
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task
    willPerformHTTPRedirection:(NSHTTPURLResponse *)response newRequest:(NSURLRequest *)request
    completionHandler:(void (^)(NSURLRequest *))completion{
    completion(fullbleed_image_redirect(request.URL)?request:nil);
}
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task
    didReceiveResponse:(NSURLResponse *)response completionHandler:(void (^)(NSURLSessionResponseDisposition))completion{
    completion(fullbleed_accept_image(response)?NSURLSessionResponseAllow:NSURLSessionResponseCancel);
}
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didReceiveData:(NSData *)data{
    fullbleed_receive_image(self.bytes,task,data);
}
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error{
    NSImage *image=error?nil:fullbleed_decode_picture(self.bytes);
    NSString *key=self.key;
    [session finishTasksAndInvalidate];
    dispatch_async(dispatch_get_main_queue(),^{fullbleed_image_finished(key,image);});
}
@end

// The attachment keeps a lightweight drawing representation. Only actual
// draws start a decode. No display link or per-document frame array.
extern NSData *fullbleed_gif_bytes(NSString *);
extern double fullbleed_gif_delay(double);
static dispatch_queue_t gifQueue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once,^{queue=dispatch_queue_create("app.fullbleed.gif",DISPATCH_QUEUE_SERIAL);});
    return queue;
}

// A one-shot export cannot wait for a later animation redraw.
static bool snapshotting;
CGImageRef fullbleed_snapshot_image(NSImage *image) {
    snapshotting=true;
    CGImageRef result=[image CGImageForProposedRect:NULL context:nil hints:nil];
    snapshotting=false;
    return result;
}

NSImage *fullbleed_gif(id source, bool local, Key width, Key height) {
    __block id reader=nil;
    __block NSImage *frame=nil;
    __block BOOL busy=NO, finished=NO;
    __block NSUInteger index=0, repeats=0, painted=0;
    __block __weak NSImage *attachment;
    __block dispatch_time_t due=DISPATCH_TIME_NOW;
    NSImage *image=[NSImage imageWithSize:NSMakeSize(width,height) flipped:NO drawingHandler:^BOOL(NSRect rect){
        if(!NSThread.isMainThread)return NO;
        // Print and PDF draws only get one pass, so provide a still immediately.
        if(snapshotting || NSPrintOperation.currentOperation){
            NSData *bytes=local?fullbleed_gif_bytes(source):source;
            NSImage *still=bytes?[[NSImage alloc] initWithData:bytes]:nil;
            [still drawInRect:rect];
            return still!=nil;
        }
        painted=pagePaint;
        if(!busy && !finished){
            busy=YES;
            dispatch_block_t decode=^{@autoreleasepool {
                NSData *bytes=reader?nil:(local?fullbleed_gif_bytes(source):source);
                if(bytes) reader=CFBridgingRelease(CGImageSourceCreateWithData((__bridge CFDataRef)bytes,
                    (__bridge CFDictionaryRef)@{(__bridge NSString *)kCGImageSourceShouldCache:@NO}));
                CGImageSourceRef src=(__bridge CGImageSourceRef)reader;
                NSUInteger count=src && [(__bridge NSString *)CGImageSourceGetType(src) isEqual:@"com.compuserve.gif"]?CGImageSourceGetCount(src):0;
                NSDictionary *props=count?CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(src,index,NULL)):nil;
                NSDictionary *gif=props[(__bridge NSString *)kCGImagePropertyGIFDictionary];
                NSNumber *delay=gif[(__bridge NSString *)kCGImagePropertyGIFUnclampedDelayTime]?:gif[(__bridge NSString *)kCGImagePropertyGIFDelayTime];
                if(bytes && count>1){
                    NSDictionary *info=CFBridgingRelease(CGImageSourceCopyProperties(src,NULL));
                    NSNumber *loops=info[(__bridge NSString *)kCGImagePropertyGIFDictionary][(__bridge NSString *)kCGImagePropertyGIFLoopCount];
                    repeats=loops?(loops.unsignedIntegerValue?:NSUIntegerMax):0;
                }
                CGImageRef bitmap=count?CGImageSourceCreateThumbnailAtIndex(src,index,
                    (__bridge CFDictionaryRef)fullbleed_thumbnail_options(count==1?4096:1536)):NULL;
                BOOL stop=!bitmap || count<2;
                if(++index>=count){
                    index=0;
                    if(!repeats)stop=YES;
                    else repeats--;
                }
                // Decode ahead of the deadline, then invalidate once. TextKit
                // requests another frame only if the attachment is still visible.
                dispatch_after(due,dispatch_get_main_queue(),^{
                    NSImageView *zoom=[(NSScrollView *)imagePanel.contentView documentView];
                    BOOL enlarged=imagePanel.visible && zoom.image && zoom.image==attachment;
                    if(painted!=pagePaint && !enlarged){
                        if(bitmap)CGImageRelease(bitmap);
                        busy=NO;reader=nil;frame=nil;index=0;due=DISPATCH_TIME_NOW;
                        return;
                    }
                    if(bitmap){
                        frame=[[NSImage alloc] initWithCGImage:bitmap size:NSZeroSize];
                        CGImageRelease(bitmap);
                    }
                    if(!frame)frame=[NSImage imageWithSystemSymbolName:@"photo.badge.exclamationmark" accessibilityDescription:@"Image unavailable"];
                    finished=stop;
                    busy=NO;
                    if(stop)reader=nil;
                    due=dispatch_time(DISPATCH_TIME_NOW,fullbleed_gif_delay(delay.doubleValue)*NSEC_PER_SEC);
                    pageText.needsDisplay=YES;
                    if(enlarged)zoom.needsDisplay=YES;
                });
            }};
            // Skip attachments swept past in a fast scroll. A later paint
            // restarts playback without holding onto earlier frame buffers.
            if(frame)dispatch_async(gifQueue(),decode);
            else dispatch_after(dispatch_time(DISPATCH_TIME_NOW,50*NSEC_PER_MSEC),dispatch_get_main_queue(),^{
                if(painted==pagePaint)dispatch_async(gifQueue(),decode);
                else busy=NO;
            });
        }
        [frame drawInRect:rect fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0 respectFlipped:YES hints:nil];
        return YES;
    }];
    attachment=image;
    image.cacheMode=NSImageCacheNever;
    return image;
}
