// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#import <Foundation/Foundation.h>

#include "gdxsv_http_stream.h"
#include "oslib/http_client.h"

@interface GdxsvHttpStreamDelegate : NSObject <NSURLSessionDataDelegate>
{
@public
	const GdxsvHttpStream::DataFn *on_data;
	int status;
	dispatch_semaphore_t completed;
}
@end

@implementation GdxsvHttpStreamDelegate

- (instancetype)init
{
	self = [super init];
	if (self != nil)
	{
		status = 0;
		completed = dispatch_semaphore_create(0);
	}
	return self;
}

- (void)dealloc
{
	dispatch_release(completed);
	[super dealloc];
}

- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task
	didReceiveResponse:(NSURLResponse *)response completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler
{
	if ([response isKindOfClass:[NSHTTPURLResponse class]])
		status = (int)[(NSHTTPURLResponse *)response statusCode];
	completionHandler(status == 200 ? NSURLSessionResponseAllow : NSURLSessionResponseCancel);
}

- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didReceiveData:(NSData *)data
{
	__block bool keep = true;
	[data enumerateByteRangesUsingBlock:^(const void *bytes, NSRange range, BOOL *stop) {
		keep = (*on_data)(static_cast<const uint8_t *>(bytes), range.length);
		if (!keep)
			*stop = YES;
	}];
	if (!keep)
		[task cancel];
}

- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error
{
	dispatch_semaphore_signal(completed);
}

@end

int GdxsvHttpStream::Get(const std::string &url, const DataFn &on_data, int stall_ms)
{
	if (aborted_)
		return 0;
	int status = 0;
	@autoreleasepool {
		NSURL *ns_url = [NSURL URLWithString:[NSString stringWithUTF8String:url.c_str()]];
		if (ns_url == nil)
			return 0;
		NSString *user_agent = [NSString stringWithCString:http::getUserAgent().c_str()
			encoding:[NSString defaultCStringEncoding]];
		NSMutableURLRequest *request = [NSMutableURLRequest requestWithURL:ns_url];
		[request setCachePolicy:NSURLRequestReloadIgnoringLocalCacheData];
		[request setHTTPShouldHandleCookies:NO];
		[request setValue:user_agent forHTTPHeaderField:@"User-Agent"];

		NSURLSessionConfiguration *configuration = [NSURLSessionConfiguration ephemeralSessionConfiguration];
		configuration.URLCache = nil;
		configuration.HTTPShouldSetCookies = NO;
		configuration.timeoutIntervalForRequest = stall_ms / 1000.0;
		GdxsvHttpStreamDelegate *delegate = [[GdxsvHttpStreamDelegate alloc] init];
		delegate->on_data = &on_data;
		NSOperationQueue *queue = [[NSOperationQueue alloc] init];
		queue.maxConcurrentOperationCount = 1;
		NSURLSession *session = [[NSURLSession sessionWithConfiguration:configuration delegate:delegate delegateQueue:queue] retain];
		[queue release];
		NSURLSessionDataTask *task = [session dataTaskWithRequest:request];
		{
			std::lock_guard<std::mutex> lock(mtx_);
			if (!aborted_)
			{
				handle_ = task;
				[task resume];
			}
		}
		if (handle_ != nullptr)
			dispatch_semaphore_wait(delegate->completed, DISPATCH_TIME_FOREVER);
		{
			std::lock_guard<std::mutex> lock(mtx_);
			handle_ = nullptr;
		}
		status = delegate->status;
		[session invalidateAndCancel];
		[session release];
		[delegate release];
	}
	return status;
}

void GdxsvHttpStream::Abort()
{
	std::lock_guard<std::mutex> lock(mtx_);
	aborted_ = true;
	if (handle_ != nullptr)
		[static_cast<NSURLSessionDataTask *>(handle_) cancel];
}
