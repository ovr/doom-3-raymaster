// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#include "Job.h"

#include "Ops.h"

#include <algorithm>
#include <cmath>
#include <chrono>

namespace texgen {

namespace {

// A map of a material changes the model: colour, normal, colour again. Loading one takes seconds,
// so they stay, this many at most and only while this much memory is free beside them: the engine
// in the same process loads what the jobs make.
constexpr size_t MAX_LOADED_MODELS = 4;
constexpr uint64_t MIN_FREE_VIDEO_BYTES = 3ULL * 1024 * 1024 * 1024;
constexpr uint64_t MIN_FREE_SYSTEM_BYTES = 4ULL * 1024 * 1024 * 1024;

[[nodiscard]] bool Load( const std::string & path, const char * what, Image & image, std::string & error ) {
	if ( path.empty() ) {
		error = std::string( "the job has no " ) + what;
		return false;
	}
	if ( !LoadTGA( path, image, error ) ) {
		return false;
	}
	// a 32 bit file whose alpha says nothing is a 24 bit picture
	if ( image.channels == 4 ) {
		bool opaque = true;
		for ( size_t i = 3; i < image.pixels.size() && opaque; i += 4 ) {
			opaque = image.pixels[i] >= 1.0f;
		}
		if ( opaque ) {
			image = WithChannels( image, 3 );
		}
	}
	return true;
}

// the stored form of a kind of map
[[nodiscard]] Image Finished( Image image, MapKind kind ) {
	const int channels = ( kind == MapKind::MASK ) ? 1 : ( kind == MapKind::NORMAL || image.channels < 4 ) ? 3
																										   : 4;
	if ( image.channels != channels ) {
		image = WithChannels( image, channels );
	}
	if ( kind == MapKind::NORMAL ) {
		Renormalize( image );
	}
	return image;
}

} // namespace

void OutputSize( const Job & job, int inputWidth, int inputHeight, int & width, int & height ) {
	const int scale = ( job.operation == Operation::MODEL ) ? std::max( job.scale, 1 ) : 1;
	width = inputWidth * scale;
	height = inputHeight * scale;
	const int longer = std::max( width, height );
	if ( job.operation == Operation::MODEL && job.maxSize > 0 && longer > job.maxSize ) {
		// by halves, so that a texture stays a power of two
		int shift = 0;
		while ( ( longer >> shift ) > job.maxSize ) {
			shift++;
		}
		width = std::max( width >> shift, 1 );
		height = std::max( height >> shift, 1 );
	}
}

Runner::Runner( const DeviceDesc & device_, bool keepLoaded_ ) : device( device_ ), keepLoaded( keepLoaded_ ) {
}

Runner::~Runner() = default;

void Runner::Cancel() {
	cancel = true;
	const std::scoped_lock lock( sessionMutex );
	if ( active != nullptr ) {
		active->Terminate();
	}
}

void Runner::Unload() {
	// a session's end takes long: outside the lock, which LoadedModels waits for
	std::vector<std::unique_ptr<Session>> dropped;
	const std::scoped_lock lock( sessionMutex );
	active = nullptr;
	dropped.swap( sessions );
}

std::vector<std::string> Runner::LoadedModels() {
	const std::scoped_lock lock( sessionMutex );
	std::vector<std::string> ids;
	for ( const std::unique_ptr<Session> & session : sessions ) {
		ids.push_back( session->Model().id );
	}
	return ids;
}

bool Runner::RoomForAnother() const {
	if ( device.kind != DeviceKind::CPU ) {
		uint64_t budget = 0;
		uint64_t usage = 0;
		if ( VideoMemory( ( device.kind == DeviceKind::AUTO ) ? BestAdapter() : device.adapter, budget, usage ) ) {
			return budget > usage && budget - usage >= MIN_FREE_VIDEO_BYTES;
		}
	}
	return FreeSystemMemory() >= MIN_FREE_SYSTEM_BYTES;
}

void Runner::MakeRoom() {
	for ( ;; ) {
		{
			const std::scoped_lock lock( sessionMutex );
			if ( sessions.empty() ) {
				return;
			}
		}
		if ( keepLoaded && sessions.size() < MAX_LOADED_MODELS && RoomForAnother() ) {
			return;
		}
		std::unique_ptr<Session> dropped;
		const std::scoped_lock lock( sessionMutex );
		dropped = std::move( sessions.front() );
		sessions.erase( sessions.begin() );
	}
}

void Runner::SetDevice( const DeviceDesc & device_, bool keepLoaded_ ) {
	if ( device.kind != device_.kind || device.adapter != device_.adapter ) {
		Unload();
	}
	device = device_;
	keepLoaded = keepLoaded_;
}

bool Runner::RunModel( const Job & job, const Image & input, const Progress & progress, Image & output, JobResult & result,
	std::string & error ) {
	if ( job.model.path.empty() ) {
		error = "the job has no model";
		return false;
	}
	Session * session = nullptr;
	{
		const std::scoped_lock lock( sessionMutex );
		const auto found = std::ranges::find_if( sessions, [&]( const std::unique_ptr<Session> & one ) { return one->Model().path == job.model.path; } );
		if ( found != sessions.end() ) {
			std::rotate( found, found + 1, sessions.end() );
			session = sessions.back().get();
		}
	}
	if ( session == nullptr ) {
		if ( progress ) {
			progress( 0.0f, "model" );
		}
		MakeRoom();
		auto loaded = std::make_unique<Session>();
		if ( !loaded->Load( job.model, device, error ) ) {
			// the memory may be with the other models: once more without them
			if ( LoadedModels().empty() ) {
				return false;
			}
			Unload();
			error.clear();
			loaded = std::make_unique<Session>();
			if ( !loaded->Load( job.model, device, error ) ) {
				return false;
			}
		}
		const std::scoped_lock lock( sessionMutex );
		sessions.push_back( std::move( loaded ) );
		session = sessions.back().get();
	}
	{
		const std::scoped_lock lock( sessionMutex );
		active = session;
	}
	// Cancel must not reach a session of a job that is over
	struct idle_t {
		Runner & runner;
		~idle_t() {
			const std::scoped_lock lock( runner.sessionMutex );
			runner.active = nullptr;
		}
	} idle{ *this };
	result.device = session->DeviceName();

	// the model sees the colour; an alpha goes around it
	const Image colour = ( input.channels == 4 ) ? WithChannels( input, 3 ) : input;
	TileSpec spec;
	spec.tile = job.model.tile;
	spec.overlap = job.model.overlap;
	spec.multiple = job.model.multiple;
	spec.fixed = job.model.fixedTile;
	result.tiles = TileCount( colour.width, colour.height, spec );
	const TileFunction run = [session]( const Image & tile, Image & out, std::string & tileError ) {
		return session->Run( tile, out, tileError );
	};
	const Edge edge = job.repeats ? Edge::WRAP : Edge::CLAMP;
	if ( !RunTiled( colour, job.model.scale, spec, edge, run, progress, &cancel, output, error ) ) {
		if ( cancel ) {
			error = "cancelled";
		}
		return false;
	}
	if ( job.kind == MapKind::NORMAL && job.model.zeroBlue ) {
		if ( output.channels < 3 ) {
			error = job.model.id + ": a normal map model with fewer than three channels";
			return false;
		}
		RestoreZ( output );
	}
	return true;
}

bool Runner::Run( const Job & job, const Progress & progress, JobResult & result, std::string & error ) {
	const auto start = std::chrono::steady_clock::now();
	cancel = false;
	result = {};
	if ( job.output.empty() ) {
		error = "the job has no output";
		return false;
	}
	Image input;
	if ( !Load( job.input, "input", input, error ) ) {
		return false;
	}
	const Edge edge = job.repeats ? Edge::WRAP : Edge::CLAMP;
	Image output;
	switch ( job.operation ) {
		case Operation::MODEL: {
			if ( !RunModel( job, input, progress, output, result, error ) ) {
				if ( !keepLoaded ) {
					Unload();
				}
				return false;
			}
			if ( !keepLoaded ) {
				Unload();
			}
			if ( progress ) {
				progress( 1.0f, "finish" );
			}
			int width = 0;
			int height = 0;
			OutputSize( job, input.width, input.height, width, height );
			if ( !job.base.empty() ) {
				// the detail takes the base map's size, whatever the model made
				Image base;
				if ( !LoadTGA( job.base, base, error ) ) {
					return false;
				}
				base = Finished( std::move( base ), MapKind::NORMAL );
				Image detail = Finished( std::move( output ), MapKind::NORMAL );
				if ( detail.width != base.width || detail.height != base.height ) {
					detail = Resize( detail, base.width, base.height, edge );
				}
				output = CombineNormals( base, detail, job.detail );
			} else if ( output.width != width || output.height != height ) {
				output = Resize( output, width, height, edge );
			}
			if ( job.kind == MapKind::COLOR && input.channels == 4 ) {
				output = WithChannels( output, 4 );
				SetChannel( output, 3, Resize( Channel( input, 3 ), output.width, output.height, edge ) );
			}
			break;
		}
		case Operation::HEIGHT_FROM_NORMAL:
			output = HeightFromNormal( Finished( std::move( input ), MapKind::NORMAL ), edge );
			break;
		case Operation::NORMAL_FROM_HEIGHT:
			output = NormalFromHeight( WithChannels( input, 1 ), job.strength, edge );
			break;
		case Operation::OCCLUSION_FROM_HEIGHT: {
			// both in pixels of a 64 and a 1024 wide map: the same picture at any size
			const float size = static_cast<float>( input.width );
			const int radius = std::max( 2, static_cast<int>( std::lround( static_cast<float>( job.radius ) * size / 1024.0f ) ) );
			output = OcclusionFromHeight( WithChannels( input, 1 ), job.strength * size / 64.0f, radius, job.directions, edge );
			break;
		}
		case Operation::ROUGHNESS_FROM_SPECULAR:
			output = RoughnessFromSpecular( WithChannels( input, 3 ), job.gloss );
			break;
		case Operation::METALNESS_FROM_SPECULAR: {
			Image specular;
			if ( !Load( job.second, "specular map", specular, error ) ) {
				return false;
			}
			if ( specular.width != input.width || specular.height != input.height ) {
				specular = Resize( specular, input.width, input.height, edge );
			}
			output = MetalnessFromSpecular( WithChannels( input, 3 ), WithChannels( specular, 3 ) );
			break;
		}
	}
	if ( cancel ) {
		error = "cancelled";
		return false;
	}
	output = Finished( std::move( output ), job.kind );
	if ( !SaveTGA( job.output, output, error ) ) {
		return false;
	}
	result.width = output.width;
	result.height = output.height;
	result.channels = output.channels;
	result.seconds = std::chrono::duration<double>( std::chrono::steady_clock::now() - start ).count();
	return true;
}

} // namespace texgen
