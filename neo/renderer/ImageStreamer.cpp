// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma hdrstop
#include "../idlib/precompiled.h"

#include "tr_local.h"
#include "ImageStreamer.h"

#include <cstdio>

uint64 imageStreamRequest_t::Bytes() const {
	uint64 bytes = 0;
	for ( const imageStreamRead_t & r : reads ) {
		bytes += static_cast<uint64>( r.place.dataSize );
	}
	return bytes;
}

imageBakeJob_t::~imageBakeJob_t() {
	if ( pic != nullptr ) {
		Mem_Free( pic );
	}
}

// off the main thread: plain C files, never fileSystem
static bool R_ReadLevels( imageStreamRequest_t & request ) {
	FILE * file = nullptr;
	if ( fopen_s( &file, request.osPath.c_str(), "rb" ) != 0 || file == nullptr ) {
		return false;
	}
	bool ok = true;
	for ( imageStreamRead_t & r : request.reads ) {
		r.data.resize( static_cast<size_t>( r.place.dataSize ) );
		if ( _fseeki64( file, r.place.offset, SEEK_SET ) != 0 || fread( r.data.data(), 1, r.data.size(), file ) != r.data.size() ) {
			ok = false;
			break;
		}
	}
	fclose( file );
	return ok;
}

void idImageStreamer::Request( std::unique_ptr<imageStreamRequest_t> request ) {
	{
		std::scoped_lock lock( mutex );
		if ( !thread.joinable() ) {
			thread = std::jthread( [this]( std::stop_token stop ) { Work( stop ); } );
		}
		queued.push_back( std::move( request ) );
	}
	wake.notify_one();
}

void idImageStreamer::Cancel( const idImage * image ) {
	std::scoped_lock lock( mutex );
	std::erase_if( queued, [image]( const std::unique_ptr<imageStreamRequest_t> & r ) { return r->image == image; } );
	std::erase_if( read, [image]( const std::unique_ptr<imageStreamRequest_t> & r ) { return r->image == image; } );
	std::erase_if( bakes, [image]( const std::unique_ptr<imageBakeJob_t> & job ) { return job->image == image; } );
	std::erase_if( baked, [image]( const std::unique_ptr<imageBakeJob_t> & job ) { return job->image == image; } );
}

std::vector<std::unique_ptr<imageStreamRequest_t>> idImageStreamer::Take( uint64 budget, bool wait ) {
	std::unique_lock lock( mutex );
	if ( wait ) {
		finished.wait( lock, [this] { return queued.empty() && reading == 0; } );
	}
	std::vector<std::unique_ptr<imageStreamRequest_t>> taken;
	uint64 bytes = 0;
	while ( !read.empty() && ( taken.empty() || bytes < budget ) ) {
		bytes += read.front()->Bytes();
		taken.push_back( std::move( read.front() ) );
		read.pop_front();
	}
	return taken;
}

void idImageStreamer::Return( std::vector<std::unique_ptr<imageStreamRequest_t>> & rest, size_t first ) {
	std::scoped_lock lock( mutex );
	for ( size_t i = rest.size(); i > first; i-- ) {
		read.push_front( std::move( rest[i - 1] ) );
	}
}

int idImageStreamer::Pending() const {
	std::scoped_lock lock( mutex );
	return static_cast<int>( queued.size() + read.size() ) + reading;
}

void idImageStreamer::Bake( std::unique_ptr<imageBakeJob_t> job ) {
	{
		std::scoped_lock lock( mutex );
		if ( !baker.joinable() ) {
			baker = std::jthread( [this]( std::stop_token stop ) { BakeWork( stop ); } );
		}
		bakes.push_back( std::move( job ) );
	}
	bakeWake.notify_one();
}

std::vector<std::unique_ptr<imageBakeJob_t>> idImageStreamer::TakeBaked( bool wait ) {
	std::unique_lock lock( mutex );
	if ( wait ) {
		bakeFinished.wait( lock, [this] { return bakes.empty() && baking == 0; } );
	}
	std::vector<std::unique_ptr<imageBakeJob_t>> taken;
	while ( !baked.empty() ) {
		taken.push_back( std::move( baked.front() ) );
		baked.pop_front();
	}
	return taken;
}

void idImageStreamer::Stop() {
	for ( std::jthread * worker : { &thread, &baker } ) {
		if ( worker->joinable() ) {
			worker->request_stop();
			worker->join();
		}
	}
	std::scoped_lock lock( mutex );
	queued.clear();
	read.clear();
	reading = 0;
	bakes.clear();
	baked.clear();
	baking = 0;
}

void idImageStreamer::BakeWork( std::stop_token stop ) {
	while ( true ) {
		std::unique_ptr<imageBakeJob_t> job;
		{
			std::unique_lock lock( mutex );
			if ( !bakeWake.wait( lock, stop, [this] { return !bakes.empty(); } ) ) {
				return;
			}
			job = std::move( bakes.front() );
			bakes.pop_front();
			baking++;
		}
		if ( job->run != nullptr ) {
			job->run( *job );
		}
		{
			std::scoped_lock lock( mutex );
			baking--;
			baked.push_back( std::move( job ) );
		}
		bakeFinished.notify_all();
	}
}

void idImageStreamer::Work( std::stop_token stop ) {
	while ( true ) {
		std::unique_ptr<imageStreamRequest_t> request;
		{
			std::unique_lock lock( mutex );
			if ( !wake.wait( lock, stop, [this] { return !queued.empty(); } ) ) {
				return;
			}
			request = std::move( queued.front() );
			queued.pop_front();
			reading++;
		}
		request->ok = R_ReadLevels( *request );
		{
			std::scoped_lock lock( mutex );
			reading--;
			read.push_back( std::move( request ) );
		}
		finished.notify_all();
	}
}
