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
	bimageLevelPlace_t	place;
	std::vector<byte>	data;
};

// The levels a texture lacks: the main thread fills in where they lie, the thread reads them.
struct imageStreamRequest_t {
	idImage *						image = nullptr;
	uint32							generation = 0;	// the image's when asked; another one drops the request
	idStr							osPath;
	std::vector<imageStreamRead_t>	reads;
	bool							ok = false;
	uint64							Bytes() const;
};

// One thread reads the requests in order from files it opens itself, without fileSystem; the main thread takes
// what is read and hands it to the backend.
class idImageStreamer {
public:
	~idImageStreamer() { Stop(); }

	void	Request( std::unique_ptr<imageStreamRequest_t> request );
	// drops the image's queued requests; one being read comes back and its generation drops it
	void	Cancel( const idImage * image );
	// What is read, in order, up to budget bytes (one request at least); with wait, once every request is read.
	std::vector<std::unique_ptr<imageStreamRequest_t>>	Take( uint64 budget, bool wait );
	int		Pending() const;
	// joins the thread and drops every request
	void	Stop();

private:
	void	Work( std::stop_token stop );

	mutable std::mutex					mutex;
	std::condition_variable_any			wake;
	std::condition_variable_any			finished;
	std::deque<std::unique_ptr<imageStreamRequest_t>>	queued;
	std::deque<std::unique_ptr<imageStreamRequest_t>>	read;
	int									reading = 0;
	std::jthread						thread;
};

#endif // __IMAGESTREAMER_H__
