// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#pragma once

#include "Runtime.h"
#include "Tiler.h"

#include <mutex>

/*
	A job makes one map from files into one file; a material's maps are so many jobs, each of
	which runs alone.

	    MODEL                     input -> the model, tile by tile -> output
	                              a 4x model for a wanted 2x: its result halved
	                              base set: the model's normals laid over the base map as detail
	    HEIGHT_FROM_NORMAL        input: a normal map
	    NORMAL_FROM_HEIGHT        input: a height
	    OCCLUSION_FROM_HEIGHT     input: a height
	    ROUGHNESS_FROM_SPECULAR   input: a specular map
	    METALNESS_FROM_SPECULAR   input: a diffuse map, second: its specular map

	A Runner runs jobs one after another on a thread of its caller's, which is not the thread
	that calls Cancel.
*/
namespace texgen {

enum class Operation {
	MODEL,
	HEIGHT_FROM_NORMAL,
	NORMAL_FROM_HEIGHT,
	OCCLUSION_FROM_HEIGHT,
	ROUGHNESS_FROM_SPECULAR,
	METALNESS_FROM_SPECULAR
};

// what the output is, and so how it is finished and stored
enum class MapKind {
	COLOR,	// 24 bit, 32 with the input's alpha resized beside the model
	NORMAL, // 24 bit, unit vectors
	MASK	// 8 bit grey
};

struct Job {
	Operation operation = Operation::MODEL;
	MapKind kind = MapKind::COLOR;
	std::string input; // TGA files, UTF-8
	std::string second;
	std::string base;
	std::string output;
	ModelDesc model;	   // MODEL
	int scale = 4;		   // MODEL: a side of the output over one of the input
	int maxSize = 4096;	   // the longer side of the output at most
	bool repeats = true;   // the texture tiles: no seam between its two ends
	float strength = 4.0f; // the height of 1 in pixels, for normals; for occlusion in pixels of a 64 wide map
	float detail = 1.0f;   // MODEL with a base: the scale of the detail's slope
	float gloss = 1.2f;	   // ROUGHNESS_FROM_SPECULAR: the G-buffer's factor
	int radius = 32;	   // OCCLUSION_FROM_HEIGHT, pixels of a 1024 wide map
	int directions = 16;
};

struct JobResult {
	int width = 0;
	int height = 0;
	int channels = 0;
	int tiles = 0; // runs of the model
	double seconds = 0.0;
	std::string device; // "DirectML", "CPU"; "" when no model ran
};

// the size of a job's output for an input of that size: what a panel shows before a run
void OutputSize( const Job & job, int inputWidth, int inputHeight, int & width, int & height );

class Runner {
public:
	// keepLoaded: the models stay in memory between the jobs, as many as the memory holds
	explicit Runner( const DeviceDesc & device = {}, bool keepLoaded = true );
	~Runner();

	// false with error set; "cancelled" after Cancel. The output is written whole or not at all.
	[[nodiscard]] bool Run( const Job & job, const Progress & progress, JobResult & result, std::string & error );
	// from any thread: the job in Run stops at its next tile
	void Cancel();
	// frees the models' memory; not while Run is in progress
	void Unload();
	// the ids of the models in memory, the last used last; from any thread
	[[nodiscard]] std::vector<std::string> LoadedModels();
	void SetDevice( const DeviceDesc & device, bool keepLoaded );

private:
	[[nodiscard]] bool RunModel( const Job & job, const Image & input, const Progress & progress, Image & output,
		JobResult & result, std::string & error );

	DeviceDesc device;
	bool keepLoaded = true;
	// before another model is loaded: the ones not used for the longest go while the memory is short
	void MakeRoom();
	[[nodiscard]] bool RoomForAnother() const;

	std::mutex sessionMutex;						// the list and the pointer, not a session's work
	std::vector<std::unique_ptr<Session>> sessions; // the last used at the back
	Session * active = nullptr;						// the one of the Run in progress
	std::atomic<bool> cancel = false;
};

} // namespace texgen
