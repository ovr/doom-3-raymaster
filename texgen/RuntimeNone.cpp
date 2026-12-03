// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#include "Runtime.h"

// The build without ONNX Runtime (no external/texgen-x64): the arithmetic works, no model loads.
namespace texgen {

namespace {

const char * const NO_RUNTIME = "this build has no ONNX Runtime: run tools\\texgen\\install-texgen.ps1, then configure and build again";

} // namespace

struct Session::Impl {
	ModelDesc model;
	std::string deviceName;
};

bool LoadRuntime( const std::string &, std::string & error ) {
	error = NO_RUNTIME;
	return false;
}

bool RuntimeLoaded() {
	return false;
}

std::string RuntimeVersion() {
	return {};
}

Session::Session() : impl( std::make_unique<Impl>() ) {
}

Session::~Session() = default;

bool Session::Load( const ModelDesc &, const DeviceDesc &, std::string & error ) {
	error = NO_RUNTIME;
	return false;
}

const std::string & Session::DeviceName() const {
	return impl->deviceName;
}

const ModelDesc & Session::Model() const {
	return impl->model;
}

bool Session::Run( const Image &, Image &, std::string & error ) {
	error = NO_RUNTIME;
	return false;
}

void Session::Terminate() {
}

} // namespace texgen
