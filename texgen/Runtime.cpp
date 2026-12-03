// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#include "Runtime.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

// no call into onnxruntime.dll before LoadRuntime: the header's own static would make one at the module's start
#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <cstring>
#include <mutex>

// the provider's own header pulls in the graphics API's headers for a second entry point we do not call
extern "C" {
ORT_API_STATUS( OrtSessionOptionsAppendExecutionProvider_DML, _In_ OrtSessionOptions * options, int device_id );
}

namespace texgen {

namespace {

std::mutex runtimeMutex;
bool runtimeLoaded = false;
std::string runtimeVersion;

[[nodiscard]] std::wstring Wide( const std::string & utf8 ) {
	if ( utf8.empty() ) {
		return {};
	}
	const int length = MultiByteToWideChar( CP_UTF8, 0, utf8.data(), static_cast<int>( utf8.size() ), nullptr, 0 );
	std::wstring wide( static_cast<size_t>( length ), L'\0' );
	MultiByteToWideChar( CP_UTF8, 0, utf8.data(), static_cast<int>( utf8.size() ), wide.data(), length );
	return wide;
}

[[nodiscard]] bool LoadModule( const std::string & folder, const char * name, std::string & error ) {
	const std::wstring path = Wide( folder + "\\" + name );
	// the altered search path looks for the module's own imports beside it
	if ( LoadLibraryExW( path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH ) == nullptr ) {
		error = std::string( name ) + " is not in " + folder + " (error " + std::to_string( GetLastError() ) + "): run tools\\texgen\\install-texgen.ps1 and build again";
		return false;
	}
	return true;
}

// one environment for the process, made at the first session
[[nodiscard]] Ort::Env & Environment() {
	// never destroyed: its destructor joins threads, which hangs at the module's unload under the loader lock
	static Ort::Env & env = *new Ort::Env( ORT_LOGGING_LEVEL_WARNING, "texgen" );
	return env;
}

[[nodiscard]] uint16_t FloatToHalf( float value ) {
	uint32_t bits = 0;
	memcpy( &bits, &value, sizeof( bits ) );
	const uint32_t sign = ( bits >> 16 ) & 0x8000u;
	int exponent = static_cast<int>( ( bits >> 23 ) & 0xff ) - 127 + 15;
	uint32_t mantissa = bits & 0x7fffffu;
	if ( exponent <= 0 ) {
		if ( exponent < -10 ) {
			return static_cast<uint16_t>( sign );
		}
		mantissa = ( mantissa | 0x800000u ) >> ( 1 - exponent );
		return static_cast<uint16_t>( sign | ( ( mantissa + 0x1000u ) >> 13 ) );
	}
	if ( exponent >= 31 ) {
		return static_cast<uint16_t>( sign | 0x7c00u );
	}
	// added, not or-ed: a mantissa that rounds up to 0x400 carries into the exponent
	return static_cast<uint16_t>( sign | ( ( static_cast<uint32_t>( exponent ) << 10 ) + ( ( mantissa + 0x1000u ) >> 13 ) ) );
}

[[nodiscard]] float HalfToFloat( uint16_t half ) {
	const uint32_t sign = ( half & 0x8000u ) << 16;
	uint32_t exponent = ( half >> 10 ) & 0x1fu;
	uint32_t mantissa = half & 0x3ffu;
	uint32_t bits = 0;
	if ( exponent == 0 ) {
		if ( mantissa != 0 ) {
			exponent = 1;
			while ( ( mantissa & 0x400u ) == 0 ) {
				mantissa <<= 1;
				exponent--;
			}
			mantissa &= 0x3ffu;
			bits = sign | ( ( exponent + 127 - 15 ) << 23 ) | ( mantissa << 13 );
		} else {
			bits = sign;
		}
	} else if ( exponent == 31 ) {
		bits = sign | 0x7f800000u | ( mantissa << 13 );
	} else {
		bits = sign | ( ( exponent + 127 - 15 ) << 23 ) | ( mantissa << 13 );
	}
	float value = 0.0f;
	memcpy( &value, &bits, sizeof( value ) );
	return value;
}

} // namespace

bool LoadRuntime( const std::string & folder, std::string & error ) {
	const std::scoped_lock lock( runtimeMutex );
	if ( runtimeLoaded ) {
		return true;
	}
	// DirectML first: ONNX Runtime asks for it by name and takes the one already loaded
	if ( !LoadModule( folder, "DirectML.dll", error ) || !LoadModule( folder, "onnxruntime.dll", error ) ) {
		return false;
	}
	const OrtApiBase * base = OrtGetApiBase();
	const OrtApi * api = base->GetApi( ORT_API_VERSION );
	if ( api == nullptr ) {
		error = std::string( "onnxruntime.dll in " ) + folder + " is version " + base->GetVersionString() + ", older than the headers of this build";
		return false;
	}
	Ort::InitApi( api );
	runtimeVersion = std::string( "ONNX Runtime " ) + base->GetVersionString();
	runtimeLoaded = true;
	return true;
}

bool RuntimeLoaded() {
	const std::scoped_lock lock( runtimeMutex );
	return runtimeLoaded;
}

std::string RuntimeVersion() {
	const std::scoped_lock lock( runtimeMutex );
	return runtimeVersion;
}

struct Session::Impl {
	ModelDesc model;
	std::string deviceName;
	std::unique_ptr<Ort::Session> session;
	Ort::RunOptions runOptions{ nullptr };
	std::string inputName;
	std::string outputName;
	bool inputHalf = false;
	std::vector<float> planar;
	std::vector<uint16_t> halves;

	[[nodiscard]] bool Make( bool gpu, int adapter, std::string & error ) {
		try {
			Ort::SessionOptions options;
			options.SetGraphOptimizationLevel( GraphOptimizationLevel::ORT_ENABLE_ALL );
			if ( gpu ) {
				// what the DirectML provider asks of a session
				options.DisableMemPattern();
				options.SetExecutionMode( ExecutionMode::ORT_SEQUENTIAL );
				Ort::ThrowOnError( OrtSessionOptionsAppendExecutionProvider_DML( options, adapter ) );
			}
			session = std::make_unique<Ort::Session>( Environment(), Wide( model.path ).c_str(), options );
			Ort::AllocatorWithDefaultOptions allocator;
			inputName = session->GetInputNameAllocated( 0, allocator ).get();
			outputName = session->GetOutputNameAllocated( 0, allocator ).get();
			const ONNXTensorElementDataType type = session->GetInputTypeInfo( 0 ).GetTensorTypeAndShapeInfo().GetElementType();
			if ( type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT && type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16 ) {
				error = model.path + ": the input is neither float nor half";
				session.reset();
				return false;
			}
			inputHalf = type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16;
			runOptions = Ort::RunOptions();
			deviceName = gpu ? "DirectML" : "CPU";
			return true;
		} catch ( const Ort::Exception & e ) {
			error = model.path + ": " + e.what();
			session.reset();
			return false;
		}
	}
};

Session::Session() : impl( std::make_unique<Impl>() ) {
}

Session::~Session() = default;

bool Session::Load( const ModelDesc & model, const DeviceDesc & device, std::string & error ) {
	if ( !RuntimeLoaded() ) {
		error = "ONNX Runtime is not loaded";
		return false;
	}
	impl->model = model;
	if ( device.kind != DeviceKind::CPU ) {
		std::string gpuError;
		if ( impl->Make( true, ( device.kind == DeviceKind::AUTO ) ? BestAdapter() : device.adapter, gpuError ) ) {
			return true;
		}
		if ( device.kind == DeviceKind::GPU ) {
			error = gpuError;
			return false;
		}
	}
	return impl->Make( false, 0, error );
}

const std::string & Session::DeviceName() const {
	return impl->deviceName;
}

const ModelDesc & Session::Model() const {
	return impl->model;
}

void Session::Terminate() {
	if ( impl->session ) {
		impl->runOptions.SetTerminate();
	}
}

bool Session::Run( const Image & tile, Image & out, std::string & error ) {
	if ( !impl->session ) {
		error = "no model is loaded";
		return false;
	}
	const int channels = impl->model.inputChannels;
	const Image fitted = ( tile.channels == channels ) ? Image() : WithChannels( tile, channels );
	const Image & source = fitted.Empty() ? tile : fitted;
	const size_t plane = static_cast<size_t>( source.width ) * source.height;

	// the model takes planes, the picture is interleaved
	impl->planar.resize( plane * channels );
	for ( int c = 0; c < channels; c++ ) {
		float * d = impl->planar.data() + plane * c;
		const float * s = source.pixels.data() + c;
		const bool zero = impl->model.zeroBlue && c == 2;
		const bool flip = impl->model.flipGreen && c == 1;
		for ( size_t i = 0; i < plane; i++ ) {
			const float v = s[i * channels];
			d[i] = zero ? 0.0f : flip ? 1.0f - v
									  : v;
		}
	}

	try {
		const Ort::MemoryInfo memory = Ort::MemoryInfo::CreateCpu( OrtArenaAllocator, OrtMemTypeDefault );
		const int64_t shape[4] = { 1, channels, source.height, source.width };
		Ort::Value input{ nullptr };
		if ( impl->inputHalf ) {
			impl->halves.resize( impl->planar.size() );
			std::ranges::transform( impl->planar, impl->halves.begin(), FloatToHalf );
			input = Ort::Value::CreateTensor( memory, impl->halves.data(), impl->halves.size() * sizeof( uint16_t ), shape, 4,
				ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16 );
		} else {
			input = Ort::Value::CreateTensor<float>( memory, impl->planar.data(), impl->planar.size(), shape, 4 );
		}
		const char * inputNames[1] = { impl->inputName.c_str() };
		const char * outputNames[1] = { impl->outputName.c_str() };
		impl->runOptions.UnsetTerminate();
		std::vector<Ort::Value> outputs = impl->session->Run( impl->runOptions, inputNames, &input, 1, outputNames, 1 );

		const Ort::TensorTypeAndShapeInfo info = outputs[0].GetTensorTypeAndShapeInfo();
		const std::vector<int64_t> outShape = info.GetShape();
		if ( outShape.size() != 4 || outShape[0] != 1 || outShape[1] < 1 || outShape[1] > 4 ) {
			error = impl->model.path + ": the output is no picture";
			return false;
		}
		const int outChannels = static_cast<int>( outShape[1] );
		out = Image( static_cast<int>( outShape[3] ), static_cast<int>( outShape[2] ), outChannels );
		const size_t outPlane = static_cast<size_t>( out.width ) * out.height;
		const bool half = info.GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16;
		const float * floats = half ? nullptr : outputs[0].GetTensorData<float>();
		const uint16_t * halves = half ? outputs[0].GetTensorData<uint16_t>() : nullptr;
		for ( int c = 0; c < outChannels; c++ ) {
			const bool flip = impl->model.flipGreen && c == 1;
			float * d = out.pixels.data() + c;
			for ( size_t i = 0; i < outPlane; i++ ) {
				const float v = half ? HalfToFloat( halves[outPlane * c + i] ) : floats[outPlane * c + i];
				d[i * outChannels] = flip ? 1.0f - v : v;
			}
		}
		return true;
	} catch ( const Ort::Exception & e ) {
		error = ( e.GetOrtErrorCode() == ORT_FAIL && std::string( e.what() ).find( "terminate" ) != std::string::npos ) ? "cancelled" : e.what();
		return false;
	}
}

} // namespace texgen
