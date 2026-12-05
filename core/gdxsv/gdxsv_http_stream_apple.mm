// SPDX-FileCopyrightText: 2026 gdxsv contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#import <Foundation/Foundation.h>

#include <chrono>
#include <thread>

#include "gdxsv_http_stream.h"
#include "oslib/http_client.h"

@interface GdxsvHttpStreamDelegate : NSObject <NSURLSessionDataDelegate>
{
@public
	const GdxsvHttpStream::DataFn *on_data;
	NSInputStream *body_stream;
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
		on_data = nullptr;
		body_stream = nil;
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
	if (on_data == nullptr)
		return;
	__block bool keep = true;
	[data enumerateByteRangesUsingBlock:^(const void *bytes, NSRange range, BOOL *stop) {
		keep = (*on_data)(static_cast<const uint8_t *>(bytes), range.length);
		if (!keep)
			*stop = YES;
	}];
	if (!keep)
		[task cancel];
}

// The body is produced once; a second request for it (redirect, auth retry) gets nil, which fails the task.
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task
	needNewBodyStream:(void (^)(NSInputStream *))completionHandler
{
	NSInputStream *stream = body_stream;
	body_stream = nil;
	completionHandler(stream);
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

int GdxsvHttpStream::Post(const std::string &url, const BodyFn &next_body, int stall_ms)
{
	using Clock = std::chrono::steady_clock;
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
		[request setHTTPMethod:@"POST"];
		[request setCachePolicy:NSURLRequestReloadIgnoringLocalCacheData];
		[request setHTTPShouldHandleCookies:NO];
		[request setValue:user_agent forHTTPHeaderField:@"User-Agent"];
		[request setValue:@"application/octet-stream" forHTTPHeaderField:@"Content-Type"];

		NSInputStream *input = nil;
		NSOutputStream *output = nil;
		[NSStream getBoundStreamsWithBufferSize:64 * 1024 inputStream:&input outputStream:&output];
		[output open];

		NSURLSessionConfiguration *configuration = [NSURLSessionConfiguration ephemeralSessionConfiguration];
		configuration.URLCache = nil;
		configuration.HTTPShouldSetCookies = NO;
		configuration.timeoutIntervalForRequest = stall_ms / 1000.0;

		GdxsvHttpStreamDelegate *delegate = [[GdxsvHttpStreamDelegate alloc] init];
		delegate->body_stream = input;
		NSOperationQueue *queue = [[NSOperationQueue alloc] init];
		queue.maxConcurrentOperationCount = 1;
		NSURLSession *session = [[NSURLSession sessionWithConfiguration:configuration delegate:delegate delegateQueue:queue] retain];
		[queue release];
		NSURLSessionUploadTask *task = [session uploadTaskWithStreamedRequest:request];
		{
			std::lock_guard<std::mutex> lock(mtx_);
			if (!aborted_)
			{
				handle_ = task;
				[task resume];
			}
		}
		if (handle_ != nullptr)
		{
			const auto ended = [&] {
				if (dispatch_semaphore_wait(delegate->completed, DISPATCH_TIME_NOW) != 0)
					return false;
				dispatch_semaphore_signal(delegate->completed);
				return true;
			};
			// A blocking write would not return after Abort or a stall, so the
			// writer polls for buffer space instead.
			std::string piece;
			bool more = true;
			while (more && !aborted_ && !ended())
			{
				piece.clear();
				more = next_body(&piece);
				size_t sent = 0;
				auto progress = Clock::now();
				while (sent < piece.size() && !aborted_)
				{
					if ([output hasSpaceAvailable])
					{
						const NSInteger n = [output write:reinterpret_cast<const uint8_t *>(piece.data()) + sent
							maxLength:piece.size() - sent];
						if (n <= 0)
						{
							more = false;
							break;
						}
						sent += n;
						progress = Clock::now();
						continue;
					}
					if (ended() || std::chrono::milliseconds(stall_ms) < Clock::now() - progress)
					{
						more = false;
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(2));
				}
				if (sent < piece.size())
					[task cancel];
			}
			if (aborted_)
				[task cancel];
			[output close];
			if (dispatch_semaphore_wait(delegate->completed, dispatch_time(DISPATCH_TIME_NOW, (int64_t)stall_ms * NSEC_PER_MSEC)) != 0)
			{
				[task cancel];
				dispatch_semaphore_wait(delegate->completed, DISPATCH_TIME_FOREVER);
			}
		}
		else
		{
			[output close];
		}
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
