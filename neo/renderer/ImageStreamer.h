// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#ifndef __IMAGESTREAMER_H__
#define __IMAGESTREAMER_H__

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

class idImage;

struct imageStreamRead_t {
	bimageLevelPlace_t place;
	std::vector<byte> data;
};

// The levels a texture lacks: the main thread fills in where they lie, the thread reads them.
struct imageStreamRequest_t {
	idImage * image = nullptr;
	uint32 generation = 0; // the image's when asked; another one drops the request
	idStr osPath;
	std::vector<imageStreamRead_t> reads;
	bool ok = false;
	uint64 Bytes() const;
};

// An image baked from its source off the main thread (BC7 of a 4096 map takes about 0.6 s); the main
// thread writes the file and uploads the levels.
struct imageBakeJob_t {
	idImage * image = nullptr;
	uint32 generation = 0;
	idStr name; // of the generated file
	int width = 0;
	int height = 0;
	int numLevels = 0;
	textureFormat_t format = FMT_NONE;
	textureColor_t colorFormat = CFM_DEFAULT;
	bool gammaMips = false;
	byte * pic = nullptr; // the source, RGBA; Mem_Free'd by the bake
	std::unique_ptr<idBinaryImage> baked;
	void ( *run )( imageBakeJob_t & job ) = nullptr; // the bake, on the streamer's thread
	~imageBakeJob_t();
};

// One thread reads the requests in order from files it opens itself, without fileSystem; the main thread takes
// what is read and hands it to the backend.
class idImageStreamer {
public:
	~idImageStreamer() { Stop(); }

	void Request( std::unique_ptr<imageStreamRequest_t> request );
	// drops the image's queued requests and bakes; one being read or baked comes back and its generation drops it
	void Cancel( const idImage * image );
	// What is read, in order, up to budget bytes (one request at least); with wait, once every request is read.
	std::vector<std::unique_ptr<imageStreamRequest_t>> Take( uint64 budget, bool wait );
	// what the main thread had no time for, in front of what is read, in its order
	void Return( std::vector<std::unique_ptr<imageStreamRequest_t>> & rest, size_t first );
	int Pending() const;
	// a thread of its own bakes, so a long bake keeps no read waiting
	void Bake( std::unique_ptr<imageBakeJob_t> job );
	std::vector<std::unique_ptr<imageBakeJob_t>> TakeBaked( bool wait );
	// joins the threads and drops every request and bake
	void Stop();

private:
	void Work( std::stop_token stop );
	void BakeWork( std::stop_token stop );

	mutable std::mutex mutex;
	std::condition_variable_any wake;
	std::condition_variable_any finished;
	std::deque<std::unique_ptr<imageStreamRequest_t>> queued;
	std::deque<std::unique_ptr<imageStreamRequest_t>> read;
	int reading = 0;
	std::jthread thread;
	std::condition_variable_any bakeWake;
	std::condition_variable_any bakeFinished;
	std::deque<std::unique_ptr<imageBakeJob_t>> bakes;
	std::deque<std::unique_ptr<imageBakeJob_t>> baked;
	int baking = 0;
	std::jthread baker;
};

#endif // __IMAGESTREAMER_H__
