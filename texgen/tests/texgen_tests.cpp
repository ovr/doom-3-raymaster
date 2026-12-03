// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	texgenTests: the texture generator's core, on the CPU, the same result on every machine.

	    texgenTests [filter]      only the tests whose name contains the filter

	The model of the tests is tests/double.onnx (tools/texgen/make_test_model.py): every pixel
	twice a side, so what the tiles must add up to is known without it.
*/
#include "../Job.h"
#include "../Ops.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

using namespace texgen;

namespace {

int failures = 0;

#define CHECK( condition ) \
	do { \
		if ( !( condition ) ) { \
			printf( "    FAILED %s (line %d)\n", #condition, __LINE__ ); \
			failures++; \
		} \
	} while ( false )

#define CHECK_NEAR( a, b, tolerance ) \
	do { \
		const double va = ( a ); \
		const double vb = ( b ); \
		if ( !( std::fabs( va - vb ) <= ( tolerance ) ) ) { \
			printf( "    FAILED %s = %g, expected %g (line %d)\n", #a, va, vb, __LINE__ ); \
			failures++; \
		} \
	} while ( false )

[[nodiscard]] std::filesystem::path TempDir() {
	const std::filesystem::path dir = std::filesystem::temp_directory_path() / "texgenTests";
	std::filesystem::create_directories( dir );
	return dir;
}

[[nodiscard]] std::string TempFile( const char * name ) {
	return ( TempDir() / name ).string();
}

[[nodiscard]] std::string ExeDir() {
	char path[MAX_PATH] = {};
	GetModuleFileNameA( nullptr, path, MAX_PATH );
	return std::filesystem::path( path ).parent_path().string();
}

// a picture with no two neighbours alike, bytes exactly
[[nodiscard]] Image Noise( int width, int height, int channels, uint32_t seed ) {
	std::vector<uint8_t> bytes( static_cast<size_t>( width ) * height * channels );
	for ( uint8_t & b : bytes ) {
		seed = seed * 1664525u + 1013904223u;
		b = static_cast<uint8_t>( seed >> 24 );
	}
	return FromBytes( bytes, width, height, channels );
}

[[nodiscard]] Image Doubled( const Image & image ) {
	Image out( image.width * 2, image.height * 2, image.channels );
	for ( int y = 0; y < out.height; y++ ) {
		for ( int x = 0; x < out.width; x++ ) {
			std::copy_n( image.At( x / 2, y / 2 ), image.channels, out.At( x, y ) );
		}
	}
	return out;
}

[[nodiscard]] bool SameBytes( const Image & a, const Image & b ) {
	return a.width == b.width && a.height == b.height && a.channels == b.channels && ToBytes( a ) == ToBytes( b );
}

void Test_Tga() {
	for ( const int channels : { 1, 3, 4 } ) {
		const Image image = Noise( 37, 21, channels, 7u + channels );
		const std::string path = TempFile( "roundtrip.tga" );
		std::string error;
		CHECK( SaveTGA( path, image, error ) );
		Image back;
		CHECK( LoadTGA( path, back, error ) );
		CHECK( SameBytes( image, back ) );
	}

	// run length encoded, rows from the bottom: 4 x 2, a run of four and four single pixels
	const uint8_t rle[] = {
		0, 0, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0, 2, 0, 24, 0,
		0x83, 10, 20, 30,
		0x03, 1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 12, 13
	};
	const std::string path = TempFile( "rle.tga" );
	std::ofstream( path, std::ios::binary ).write( reinterpret_cast<const char *>( rle ), sizeof( rle ) );
	Image image;
	std::string error;
	CHECK( LoadTGA( path, image, error ) );
	CHECK( image.width == 4 && image.height == 2 && image.channels == 3 );
	if ( image.width == 4 && image.height == 2 && image.channels == 3 ) {
		const std::vector<uint8_t> bytes = ToBytes( image );
		// the file's second row is the picture's top one; a pixel is stored blue first
		const uint8_t expected[] = { 3, 2, 1, 6, 5, 4, 9, 8, 7, 13, 12, 11, 30, 20, 10, 30, 20, 10, 30, 20, 10, 30, 20, 10 };
		CHECK( bytes.size() == sizeof( expected ) && memcmp( bytes.data(), expected, sizeof( expected ) ) == 0 );
	}

	// a UTF-8 path outside every ANSI code page, written twice: the second takes the first's place
	const std::filesystem::path folder = TempDir() / std::wstring{ L'\x043f', L'\x0430', L'-', L'\x8cea', L'\x611f' };
	std::filesystem::create_directories( folder );
	const std::u8string wide = ( folder / "roundtrip.tga" ).u8string();
	const std::string utf8( wide.begin(), wide.end() );
	const Image picture = Noise( 5, 3, 3, 99u );
	Image again;
	CHECK( SaveTGA( utf8, picture, error ) && SaveTGA( utf8, picture, error ) );
	CHECK( LoadTGA( utf8, again, error ) && SameBytes( picture, again ) );

	Image none;
	CHECK( !LoadTGA( TempFile( "absent.tga" ), none, error ) );
	CHECK( !error.empty() );
}

void Test_Resize() {
	const Image flat( 19, 11, 3, 0.25f );
	const Image larger = Resize( flat, 64, 40, Edge::WRAP );
	const Image smaller = Resize( flat, 5, 3, Edge::CLAMP );
	CHECK( larger.width == 64 && larger.height == 40 && smaller.width == 5 && smaller.height == 3 );
	for ( const float v : larger.pixels ) {
		CHECK_NEAR( v, 0.25, 1e-5 );
	}
	for ( const float v : smaller.pixels ) {
		CHECK_NEAR( v, 0.25, 1e-5 );
	}
	const Image noise = Noise( 16, 16, 4, 3u );
	CHECK( SameBytes( Resize( noise, 16, 16, Edge::WRAP ), noise ) );
}

void Test_Tiles() {
	const TileFunction twice = []( const Image & tile, Image & out, std::string & ) {
		out = Doubled( tile );
		return true;
	};
	struct Case {
		int width, height;
		TileSpec spec;
		Edge edge;
	};
	const Case cases[] = {
		{ 64, 64, { 32, 4, 1, false }, Edge::WRAP },
		{ 100, 37, { 32, 8, 1, false }, Edge::CLAMP },
		{ 100, 37, { 48, 8, 16, false }, Edge::WRAP },
		{ 20, 300, { 64, 16, 1, true }, Edge::CLAMP },
		{ 9, 5, { 64, 16, 1, true }, Edge::WRAP },
		{ 5, 7, { 256, 16, 4, false }, Edge::CLAMP }
	};
	for ( const Case & c : cases ) {
		const Image input = Noise( c.width, c.height, 3, 11u );
		Image output;
		std::string error;
		int runs = 0;
		const TileFunction counted = [&]( const Image & tile, Image & out, std::string & tileError ) {
			runs++;
			if ( c.spec.fixed ) {
				CHECK( tile.width == c.spec.tile && tile.height == c.spec.tile );
			}
			CHECK( tile.width % c.spec.multiple == 0 && tile.height % c.spec.multiple == 0 );
			return twice( tile, out, tileError );
		};
		CHECK( RunTiled( input, 2, c.spec, c.edge, counted, nullptr, nullptr, output, error ) );
		CHECK( runs == TileCount( c.width, c.height, c.spec ) );
		CHECK( SameBytes( output, Doubled( input ) ) );
	}

	// a tile that fails, and a cancel between two tiles
	const Image input = Noise( 64, 64, 3, 5u );
	Image output;
	std::string error;
	const TileFunction broken = []( const Image &, Image &, std::string & tileError ) {
		tileError = "broken";
		return false;
	};
	CHECK( !RunTiled( input, 2, { 32, 4, 1, false }, Edge::WRAP, broken, nullptr, nullptr, output, error ) );
	CHECK( error == "broken" );
	std::atomic<bool> cancel = false;
	const Progress stop = [&]( float, const char * ) { cancel = true; };
	CHECK( !RunTiled( input, 2, { 32, 4, 1, false }, Edge::WRAP, twice, stop, &cancel, output, error ) );
	CHECK( error == "cancelled" );
}

// smooth and periodic, 0 at the corners and 1 in the middle
[[nodiscard]] Image Bump( int size ) {
	Image height( size, size, 1 );
	const float step = 2.0f * 3.14159265f / static_cast<float>( size );
	for ( int y = 0; y < size; y++ ) {
		for ( int x = 0; x < size; x++ ) {
			height.At( x, y )[0] = ( 1.0f - std::cos( static_cast<float>( x ) * step ) ) * ( 1.0f - std::cos( static_cast<float>( y ) * step ) ) * 0.25f;
		}
	}
	return height;
}

void Test_Normals() {
	const int size = 64;
	const Image height = Bump( size );
	const Image normal = NormalFromHeight( height, 8.0f, Edge::WRAP );
	// left of the top the surface rises to the right, so the normal leans left; above it, up the picture
	CHECK( normal.At( size / 4, size / 2 )[0] < 0.45f );
	CHECK( normal.At( size * 3 / 4, size / 2 )[0] > 0.55f );
	CHECK( normal.At( size / 2, size / 4 )[1] > 0.55f );
	CHECK( normal.At( size / 2, size * 3 / 4 )[1] < 0.45f );
	CHECK_NEAR( normal.At( size / 2, size / 2 )[2], 1.0, 1e-4 );

	for ( const Edge edge : { Edge::WRAP, Edge::CLAMP } ) {
		const Image back = HeightFromNormal( normal, edge );
		CHECK( back.width == size && back.height == size && back.channels == 1 );
		double worst = 0.0;
		for ( size_t i = 0; i < back.pixels.size(); i++ ) {
			worst = std::max( worst, static_cast<double>( std::fabs( back.pixels[i] - height.pixels[i] ) ) );
		}
		CHECK_NEAR( worst, 0.0, 0.02 );
	}

	// two channels and z back
	Image flat = normal;
	for ( size_t i = 2; i < flat.pixels.size(); i += 3 ) {
		flat.pixels[i] = 0.0f;
	}
	RestoreZ( flat );
	double worst = 0.0;
	for ( size_t i = 0; i < flat.pixels.size(); i++ ) {
		worst = std::max( worst, static_cast<double>( std::fabs( flat.pixels[i] - normal.pixels[i] ) ) );
	}
	CHECK_NEAR( worst, 0.0, 1e-4 );

	// a flat detail leaves the base as it is, a flat base takes the detail
	const Image up( size, size, 3, 0.5f );
	Image straight = up;
	Renormalize( straight );
	CHECK_NEAR( straight.At( 3, 3 )[2], 1.0, 1e-6 );
	const Image same = CombineNormals( normal, straight, 1.0f );
	const Image taken = CombineNormals( straight, normal, 1.0f );
	worst = 0.0;
	for ( size_t i = 0; i < normal.pixels.size(); i++ ) {
		worst = std::max( { worst, static_cast<double>( std::fabs( same.pixels[i] - normal.pixels[i] ) ),
			static_cast<double>( std::fabs( taken.pixels[i] - normal.pixels[i] ) ) } );
	}
	CHECK_NEAR( worst, 0.0, 1e-4 );
}

void Test_Occlusion() {
	// a plateau with a groove 4 pixels wide down the middle
	const int size = 64;
	Image height( size, size, 1, 1.0f );
	for ( int y = 0; y < size; y++ ) {
		for ( int x = 30; x < 34; x++ ) {
			height.At( x, y )[0] = 0.0f;
		}
	}
	const Image occlusion = OcclusionFromHeight( height, 8.0f, 16, 16, Edge::WRAP );
	CHECK_NEAR( occlusion.At( 8, 8 )[0], 1.0, 1e-6 );
	CHECK_NEAR( occlusion.At( 29, 20 )[0], 1.0, 1e-6 );
	CHECK( occlusion.At( 31, 20 )[0] < 0.5f );
	CHECK( occlusion.At( 30, 20 )[0] < occlusion.At( 8, 8 )[0] );
	CHECK_NEAR( occlusion.At( 31, 20 )[0], occlusion.At( 32, 40 )[0], 1e-6 );
	const Image flat = OcclusionFromHeight( Image( 16, 16, 1, 0.3f ), 8.0f, 8, 8, Edge::CLAMP );
	for ( const float v : flat.pixels ) {
		CHECK_NEAR( v, 1.0, 1e-6 );
	}
}

void Test_Specular() {
	CHECK_NEAR( SrgbToLinear( LinearToSrgb( 0.18f ) ), 0.18, 1e-5 );
	CHECK_NEAR( SrgbToLinear( 0.5f ), 0.21404, 1e-4 );

	Image specular( 2, 1, 3 );
	std::fill_n( specular.At( 0, 0 ), 3, 0.0f );
	std::fill_n( specular.At( 1, 0 ), 3, 0.5f );
	const Image roughness = RoughnessFromSpecular( specular, 1.2f );
	CHECK( roughness.channels == 1 );
	CHECK_NEAR( roughness.At( 0, 0 )[0], 1.0, 1e-6 );
	CHECK_NEAR( roughness.At( 1, 0 )[0], 1.0 - std::sqrt( 0.21404 ) * 1.2, 1e-3 );

	// steel: next to no diffuse under a bright reflection; plastic: the other way round; and black
	Image diffuse( 3, 1, 3 );
	Image reflect( 3, 1, 3 );
	std::fill_n( diffuse.At( 0, 0 ), 3, 0.15f );
	std::fill_n( reflect.At( 0, 0 ), 3, 0.8f );
	std::fill_n( diffuse.At( 1, 0 ), 3, 0.7f );
	std::fill_n( reflect.At( 1, 0 ), 3, 0.2f );
	const Image metalness = MetalnessFromSpecular( diffuse, reflect );
	CHECK_NEAR( metalness.At( 0, 0 )[0], 1.0, 1e-6 );
	CHECK_NEAR( metalness.At( 1, 0 )[0], 0.0, 1e-6 );
	CHECK_NEAR( metalness.At( 2, 0 )[0], 0.0, 1e-6 );
}

void Test_Jobs() {
	Runner runner( { DeviceKind::CPU, 0 }, true );
	JobResult result;
	std::string error;

	const Image height = Bump( 32 );
	const std::string heightFile = TempFile( "job_height.tga" );
	CHECK( SaveTGA( heightFile, height, error ) );

	Job job;
	job.operation = Operation::NORMAL_FROM_HEIGHT;
	job.kind = MapKind::NORMAL;
	job.input = heightFile;
	job.output = TempFile( "job_normal.tga" );
	CHECK( runner.Run( job, nullptr, result, error ) );
	CHECK( result.width == 32 && result.height == 32 && result.channels == 3 && result.device.empty() );

	job.operation = Operation::OCCLUSION_FROM_HEIGHT;
	job.kind = MapKind::MASK;
	job.output = TempFile( "job_occlusion.tga" );
	CHECK( runner.Run( job, nullptr, result, error ) );
	CHECK( result.channels == 1 );
	// the same bytes again
	Image first;
	Image second;
	CHECK( LoadTGA( job.output, first, error ) );
	CHECK( runner.Run( job, nullptr, result, error ) );
	CHECK( LoadTGA( job.output, second, error ) );
	CHECK( SameBytes( first, second ) );

	job.operation = Operation::HEIGHT_FROM_NORMAL;
	job.input = TempFile( "job_normal.tga" );
	job.output = TempFile( "job_height_back.tga" );
	CHECK( runner.Run( job, nullptr, result, error ) );

	job.input = TempFile( "absent.tga" );
	job.output = TempFile( "job_never.tga" );
	std::filesystem::remove( job.output );
	CHECK( !runner.Run( job, nullptr, result, error ) );
	CHECK( !std::filesystem::exists( job.output ) );

	int width = 0;
	int height2 = 0;
	Job sized;
	sized.scale = 4;
	sized.maxSize = 2048;
	OutputSize( sized, 1024, 512, width, height2 );
	CHECK( width == 2048 && height2 == 1024 );
	OutputSize( sized, 256, 256, width, height2 );
	CHECK( width == 1024 && height2 == 1024 );
	sized.operation = Operation::HEIGHT_FROM_NORMAL;
	OutputSize( sized, 4096, 8192, width, height2 );
	CHECK( width == 4096 && height2 == 8192 );
}

#if defined( TEXGEN_MODELS )

void Test_Model() {
	std::string error;
	if ( !LoadRuntime( ExeDir() + "\\texgen", error ) ) {
		printf( "    FAILED LoadRuntime: %s\n", error.c_str() );
		failures++;
		return;
	}
	CHECK( RuntimeLoaded() );
	CHECK( RuntimeVersion().starts_with( "ONNX Runtime " ) );

	ModelDesc model;
	model.id = "double";
	model.path = std::string( TEXGEN_TESTS_SOURCE_DIR ) + "/tests/double.onnx";
	model.scale = 2;
	model.tile = 32;
	model.overlap = 4;

	Session session;
	CHECK( session.Load( model, { DeviceKind::CPU, 0 }, error ) );
	CHECK( session.DeviceName() == "CPU" );
	const Image tile = Noise( 24, 17, 3, 2u );
	Image out;
	CHECK( session.Run( tile, out, error ) );
	CHECK( SameBytes( out, Doubled( tile ) ) );

	Session none;
	ModelDesc absent = model;
	absent.path += ".absent";
	CHECK( !none.Load( absent, { DeviceKind::CPU, 0 }, error ) );
	CHECK( !none.Run( tile, out, error ) );

	// a picture with an alpha through the tiles: the colour is the model's, the alpha is resized beside it
	const Image input = Noise( 100, 37, 4, 9u );
	const std::string inputFile = TempFile( "model_in.tga" );
	CHECK( SaveTGA( inputFile, input, error ) );
	Runner runner( { DeviceKind::CPU, 0 }, true );
	Job job;
	job.kind = MapKind::COLOR;
	job.input = inputFile;
	job.output = TempFile( "model_out.tga" );
	job.model = model;
	job.scale = 2;
	job.repeats = false;
	JobResult result;
	float last = 0.0f;
	const Progress progress = [&]( float fraction, const char * ) { last = fraction; };
	CHECK( runner.Run( job, progress, result, error ) );
	CHECK( result.width == 200 && result.height == 74 && result.channels == 4 && result.device == "CPU" );
	CHECK( result.tiles == TileCount( 100, 37, { 32, 4, 1, false } ) && result.tiles > 1 );
	CHECK( last == 1.0f );
	Image output;
	CHECK( LoadTGA( job.output, output, error ) );
	CHECK( SameBytes( WithChannels( output, 3 ), Doubled( WithChannels( input, 3 ) ) ) );

	// a 2x model for a wanted 1x: its result halved, the picture's size again
	job.scale = 1;
	CHECK( runner.Run( job, nullptr, result, error ) );
	CHECK( result.width == 100 && result.height == 37 );

	// a cancel from the progress stops at the next tile and leaves no file
	job.scale = 2;
	job.output = TempFile( "model_cancelled.tga" );
	std::filesystem::remove( job.output );
	const Progress stop = [&]( float, const char * ) { runner.Cancel(); };
	CHECK( !runner.Run( job, stop, result, error ) );
	CHECK( error == "cancelled" );
	CHECK( !std::filesystem::exists( job.output ) );
	// and the runner works after it
	CHECK( runner.Run( job, nullptr, result, error ) );
}

#endif

struct Test {
	const char * name;
	void ( *run )();
};

const Test tests[] = {
	{ "Tga", Test_Tga },
	{ "Resize", Test_Resize },
	{ "Tiles", Test_Tiles },
	{ "Normals", Test_Normals },
	{ "Occlusion", Test_Occlusion },
	{ "Specular", Test_Specular },
	{ "Jobs", Test_Jobs },
#if defined( TEXGEN_MODELS )
	{ "Model", Test_Model },
#endif
};

} // namespace

int main( int argc, char ** argv ) {
	const char * filter = ( argc > 1 ) ? argv[1] : "";
	int ran = 0;
	for ( const Test & test : tests ) {
		if ( strstr( test.name, filter ) == nullptr ) {
			continue;
		}
		const int before = failures;
		printf( "%s\n", test.name );
		test.run();
		printf( "  %s\n", ( failures == before ) ? "ok" : "FAILED" );
		ran++;
	}
	std::error_code ignored;
	std::filesystem::remove_all( TempDir(), ignored );
	printf( "%d tests, %d failed checks\n", ran, failures );
	return ( failures == 0 && ran > 0 ) ? 0 : 1;
}
