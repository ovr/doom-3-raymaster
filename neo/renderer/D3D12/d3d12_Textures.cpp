// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#pragma hdrstop
#include "../../idlib/precompiled.h"

#include <bit>
#include <string>

#include "../tr_local.h"
// the codec's parameters shadow its members (C4458), and this folder builds with /WX
#pragma warning( push )
#pragma warning( disable : 4458 )
#include "../DXT/DXTCodec.h"
#pragma warning( pop )
#include "d3d12_RenderGraph.h"
#include "d3d12_StateMap.h"
#include "d3d12_Textures.h"

namespace {

[[nodiscard]] constexpr int Blocks4( int pixels ) {
	return ( pixels + 3 ) / 4;
}

[[nodiscard]] constexpr uint64 AlignUp( uint64 value, uint64 align ) {
	return ( value + align - 1 ) & ~( align - 1 );
}

[[nodiscard]] constexpr int MaxLevels( int width, int height ) {
	int levels = 1;
	for ( int size = std::max( width, height ); size > 1; size >>= 1 ) {
		levels++;
	}
	return levels;
}

[[nodiscard]] std::wstring WideName( const char * prefix, const char * name ) {
	std::wstring wide;
	for ( const char * c : { prefix, name } ) {
		for ( ; *c != '\0'; c++ ) {
			wide.push_back( static_cast<wchar_t>( static_cast<unsigned char>( *c ) ) );
		}
	}
	return wide;
}

// GL uploads RGB565 with UNPACK_SWAP_BYTES: the words of the image files are big-endian
void SwapRow565( const byte * from, byte * to, int width ) {
	for ( int x = 0; x < width; x++ ) {
		to[x * 2] = from[x * 2 + 1];
		to[x * 2 + 1] = from[x * 2];
	}
}

[[nodiscard]] const char * FormatName( textureFormat_t format ) {
	constexpr const char * NAMES[] = { "NONE", "RGBA8", "XRGB8", "ALPHA", "L8A8", "LUM8", "INT8", "DXT1", "DXT5", "DEPTH", "X16", "Y16_X16", "RGB565", "BC4", "BC5", "BC6H", "BC7" };
	return ( format >= 0 && format < static_cast<int>( std::size( NAMES ) ) ) ? NAMES[format] : "?";
}

[[nodiscard]] d3d12TextureClass_t ClassOf( DXGI_FORMAT format ) {
	switch ( format ) {
		case DXGI_FORMAT_BC1_UNORM:			 return d3d12TextureClass_t::BC1;
		case DXGI_FORMAT_BC3_UNORM:			 return d3d12TextureClass_t::BC3;
		case DXGI_FORMAT_BC4_UNORM:			 return d3d12TextureClass_t::BC4;
		case DXGI_FORMAT_BC5_UNORM:			 return d3d12TextureClass_t::BC5;
		case DXGI_FORMAT_BC6H_UF16:			 return d3d12TextureClass_t::BC6H;
		case DXGI_FORMAT_BC7_UNORM:			 return d3d12TextureClass_t::BC7;
		case DXGI_FORMAT_R8G8B8A8_UNORM:	 return d3d12TextureClass_t::RGBA8;
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R32_FLOAT:			 return d3d12TextureClass_t::FLOAT;
		default:							 return d3d12TextureClass_t::OTHER;
	}
}

} // namespace

const char * D3D12_TextureClassName( d3d12TextureClass_t textureClass ) {
	constexpr const char * NAMES[] = { "BC1", "BC3", "BC4", "BC5", "BC6H", "BC7", "RGBA8", "float", "other" };
	static_assert( std::size( NAMES ) == static_cast<size_t>( d3d12TextureClass_t::COUNT ) );
	return NAMES[static_cast<size_t>( textureClass )];
}

uint64 D3D12_HashBytes( uint64 hash, std::span<const byte> bytes ) {
	constexpr uint64 K = 0x9FB21C651E98DF25ull;
	size_t i = 0;
	for ( ; i + 8 <= bytes.size(); i += 8 ) {
		uint64 word;
		memcpy( &word, bytes.data() + i, 8 );
		hash = std::rotl( ( hash ^ word ) * K, 29 );
	}
	uint64 tail = static_cast<uint64>( bytes.size() ) << 56;
	memcpy( &tail, bytes.data() + i, bytes.size() - i );
	return std::rotl( ( hash ^ tail ) * K, 29 );
}

idD3D12TextureStore::idD3D12TextureStore( const idD3D12Device & owner, idD3D12Graveyard & graves, idD3D12DescriptorPool & srvs,
	idD3D12DescriptorPool & rtvs, idD3D12SamplerHeap & samplerHeap, idD3D12Uploader & copies, idD3D12Barriers & batch, bool unaligned ) : device( owner ),
																																		  graveyard( graves ),
																																		  srvPool( srvs ),
																																		  rtvPool( rtvs ),
																																		  samplers( samplerHeap ),
																																		  uploader( copies ),
																																		  barriers( batch ),
																																		  unalignedBlocks( unaligned ),
																																		  heaps( owner ) {
}

// 4 KB placement takes a base level of at most 16 tiles of 4 KB (64 x 64 elements of a byte ... 16 x 16 of 16 bytes)
static bool D3D12_SmallPlacement( const D3D12_RESOURCE_DESC & desc, const d3d12FormatInfo_t & format ) {
	static constexpr uint64 TILES[5][2] = { { 64, 64 }, { 64, 32 }, { 32, 32 }, { 32, 16 }, { 16, 16 } };
	if ( !std::has_single_bit( static_cast<unsigned>( format.blockBytes ) ) || format.blockBytes > 16 ) {
		return false;
	}
	const uint64 * tile = TILES[std::countr_zero( static_cast<unsigned>( format.blockBytes ) )];
	const uint64 block = format.compressed ? 4 : 1;
	const uint64 width = ( desc.Width + block - 1 ) / block;
	const uint64 height = ( desc.Height + block - 1 ) / block;
	return ( width + tile[0] - 1 ) / tile[0] * ( ( height + tile[1] - 1 ) / tile[1] ) * desc.DepthOrArraySize <= 16;
}

idComPtr<ID3D12Resource> idD3D12TextureHeaps::Create( const D3D12_RESOURCE_DESC & desc, const d3d12FormatInfo_t & format, D3D12_RESOURCE_STATES initial,
	d3d12HeapBlock_t & block ) {
	D3D12_RESOURCE_DESC placed = desc;
	placed.Alignment = D3D12_SmallPlacement( desc, format ) ? D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT : 0;
	D3D12_RESOURCE_ALLOCATION_INFO info = device.Get().GetResourceAllocationInfo( 0, 1, &placed );
	if ( placed.Alignment != 0 && info.Alignment != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT ) {
		placed.Alignment = 0;
		info = device.Get().GetResourceAllocationInfo( 0, 1, &placed );
	}
	if ( info.SizeInBytes == UINT64_MAX || info.SizeInBytes > HEAP_BYTES ) {
		return nullptr;
	}
	uint64 offset = 0;
	size_t index = 0;
	while ( index < heaps.size() && ( heaps[index] == nullptr || !Take( *heaps[index], info.SizeInBytes, info.Alignment, offset ) ) ) {
		index++;
	}
	if ( index == heaps.size() ) {
		D3D12_HEAP_DESC heapDesc = {};
		heapDesc.SizeInBytes = HEAP_BYTES;
		heapDesc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
		heapDesc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
		heapDesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES | D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;
		auto made = std::make_unique<heap_t>();
		if ( !device.Check( device.Get().CreateHeap( &heapDesc, IID_PPV_ARGS( &made->heap ) ), "CreateHeap (textures)" ) ) {
			return nullptr;
		}
		made->heap->SetName( L"doom3 texture heap" );
		made->free[0] = HEAP_BYTES;
		for ( index = 0; index < heaps.size() && heaps[index] != nullptr; index++ ) {
		}
		if ( index == heaps.size() ) {
			heaps.push_back( nullptr );
		}
		heaps[index] = std::move( made );
		if ( !Take( *heaps[index], info.SizeInBytes, info.Alignment, offset ) ) {
			return nullptr;
		}
	}
	idComPtr<ID3D12Resource> resource;
	const d3d12HeapBlock_t taken = { static_cast<uint32>( index ), offset, info.SizeInBytes };
	if ( FAILED( device.Get().CreatePlacedResource( heaps[index]->heap.Get(), offset, &placed, initial, nullptr, IID_PPV_ARGS( &resource ) ) ) ) {
		Free( taken );
		return nullptr;
	}
	block = taken;
	return resource;
}

bool idD3D12TextureHeaps::Take( heap_t & heap, uint64 size, uint64 alignment, uint64 & offset ) {
	for ( auto range = heap.free.begin(); range != heap.free.end(); ++range ) {
		const uint64 start = ( range->first + alignment - 1 ) / alignment * alignment;
		const uint64 end = range->first + range->second;
		if ( start + size > end ) {
			continue;
		}
		const uint64 before = start - range->first;
		heap.free.erase( range );
		if ( before > 0 ) {
			heap.free[start - before] = before;
		}
		if ( start + size < end ) {
			heap.free[start + size] = end - start - size;
		}
		heap.used += size;
		offset = start;
		return true;
	}
	return false;
}

void idD3D12TextureHeaps::Free( const d3d12HeapBlock_t & block ) {
	if ( block.size == 0 || block.heap >= heaps.size() || heaps[block.heap] == nullptr ) {
		return;
	}
	heap_t & heap = *heaps[block.heap];
	heap.used -= block.size;
	uint64 start = block.offset;
	uint64 size = block.size;
	auto next = heap.free.lower_bound( start );
	if ( next != heap.free.begin() ) {
		auto previous = std::prev( next );
		if ( previous->first + previous->second == start ) {
			start = previous->first;
			size += previous->second;
			heap.free.erase( previous );
		}
	}
	if ( next != heap.free.end() && next->first == block.offset + block.size ) {
		size += next->second;
		heap.free.erase( next );
	}
	heap.free[start] = size;
	if ( heap.used == 0 ) {
		// one empty heap stays for the next raise
		for ( size_t i = 0; i < heaps.size(); i++ ) {
			if ( i != block.heap && heaps[i] != nullptr && heaps[i]->used == 0 ) {
				heaps[block.heap] = nullptr;
				break;
			}
		}
	}
}

void idD3D12TextureHeaps::DestroyAll() {
	heaps.clear();
}

int idD3D12TextureHeaps::Heaps() const {
	int count = 0;
	for ( const std::unique_ptr<heap_t> & heap : heaps ) {
		count += ( heap != nullptr ) ? 1 : 0;
	}
	return count;
}

uint64 idD3D12TextureHeaps::Used() const {
	uint64 used = 0;
	for ( const std::unique_ptr<heap_t> & heap : heaps ) {
		used += ( heap != nullptr ) ? heap->used : 0;
	}
	return used;
}

// Never uploaded again, so they go to ALL_SHADER_RESOURCE for good.
void idD3D12TextureStore::CreateDefaults() {
	const d3d12FormatInfo_t format = D3D12_FormatFor( FMT_RGBA8, CFM_DEFAULT, textureRole_t::SAMPLED, 1, 1, true );
	constexpr byte BLACK[4] = { 0, 0, 0, 255 };
	for ( const textureKind_t kind : { textureKind_t::TEX_2D, textureKind_t::TEX_CUBE } ) {
		d3d12TextureSurface_t & surface = fallbacks[static_cast<size_t>( kind )];
		if ( !CreateSurface( surface, format, kind, 1, 1, 1, ( kind == textureKind_t::TEX_2D ) ? "_d3d12Black2D" : "_d3d12BlackCube" ) ) {
			continue;
		}
		for ( int face = 0; face < surface.faces; face++ ) {
			static_cast<void>( CopyRegion( surface, format, static_cast<UINT>( face ), true, 1, 1, BLACK, sizeof( BLACK ), false ) );
		}
		const idD3D12BarrierSource scope( barriers, d3d12BarrierSource_t::COPIES );
		barriers.Transition( *surface.resource.Get(), surface.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE );
	}
}

bool idD3D12TextureStore::CreateSurface( d3d12TextureSurface_t & surface, const d3d12FormatInfo_t & format, textureKind_t kind, int width,
	int height, int levels, const char * name, bool placed ) {
	const int faces = ( kind == textureKind_t::TEX_CUBE ) ? 6 : 1;
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = static_cast<UINT64>( width );
	desc.Height = static_cast<UINT>( height );
	desc.DepthOrArraySize = static_cast<UINT16>( faces );
	desc.MipLevels = static_cast<UINT16>( levels );
	desc.Format = format.resource;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	desc.Flags = ( format.rtv != DXGI_FORMAT_UNKNOWN ) ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE;
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	const D3D12_RESOURCE_STATES initial = D3D12_CreatedTextureState( device, D3D12_RESOURCE_STATE_COPY_DEST );
	surface.block = {};
	if ( placed && desc.Flags == D3D12_RESOURCE_FLAG_NONE ) {
		surface.resource = heaps.Create( desc, format, initial, surface.block );
	}
	if ( !surface.resource
		&& !device.Check( device.Get().CreateCommittedResource( &heap, D3D12_HEAP_FLAG_NONE, &desc, initial, nullptr, IID_PPV_ARGS( &surface.resource ) ),
			"CreateCommittedResource (texture)" ) ) {
		return false;
	}
	surface.resource->SetName( WideName( "doom3 texture ", name ).c_str() );
	surface.format = format.resource;
	surface.state = {};
	surface.state.current = initial;
	surface.state.sampledUnnamed = true; // Read
	surface.width = width;
	surface.height = height;
	surface.levels = levels;
	surface.faces = faces;
	surface.bytes = ( surface.block.size > 0 ) ? surface.block.size : device.Get().GetResourceAllocationInfo( 0, 1, &desc ).SizeInBytes;

	D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
	view.Format = format.srv;
	view.Shader4ComponentMapping = format.mapping;
	if ( kind == textureKind_t::TEX_CUBE ) {
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
		view.TextureCube.MipLevels = static_cast<UINT>( levels );
	} else {
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		view.Texture2D.MipLevels = static_cast<UINT>( levels );
	}
	surface.srv = srvPool.Allocate();
	srvPool.CreateSrv( surface.srv, *surface.resource.Get(), view );
	if ( format.rtv != DXGI_FORMAT_UNKNOWN ) {
		D3D12_RENDER_TARGET_VIEW_DESC target = {};
		target.Format = format.rtv;
		target.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
		surface.rtv = rtvPool.Allocate();
		device.Get().CreateRenderTargetView( surface.resource.Get(), &target, rtvPool.Cpu( surface.rtv ) );
	}
	return true;
}

textureHandle_t idD3D12TextureStore::Create( const idImageOpts & opts, textureRole_t role, const samplerDesc_t & sampler, const char * name,
	int firstLevel ) {
	const char * debugName = ( name != nullptr ) ? name : "";
	const textureKind_t kind = ( opts.textureType == TT_CUBIC ) ? textureKind_t::TEX_CUBE : textureKind_t::TEX_2D;
	const int width = Max( 1, opts.width );
	const int height = ( kind == textureKind_t::TEX_CUBE ) ? width : Max( 1, opts.height );
	const d3d12FormatInfo_t format = D3D12_FormatFor( opts.format, opts.colorFormat, role, width, height, unalignedBlocks );
	if ( format.resource == DXGI_FORMAT_UNKNOWN ) {
		common->Warning( "d3d12: texture '%s' has no format (%d)", debugName, static_cast<int>( opts.format ) );
		return textureHandle_t::NONE;
	}
	d3d12Texture_t texture;
	texture.opts = opts;
	texture.role = role;
	texture.kind = kind;
	texture.format = format;
	texture.sampler = D3D12_PackSampler( sampler );
	texture.name = debugName;
	const int levels = idMath::ClampInt( 1, MaxLevels( width, height ), opts.numLevels );
	texture.allLevels = levels;
	texture.firstLevel = ( kind == textureKind_t::TEX_2D && role == textureRole_t::SAMPLED ) ? idMath::ClampInt( 0, levels - 1, firstLevel ) : 0;
	const int first = texture.firstLevel;
	if ( !CreateSurface( texture.surface, format, kind, Max( 1, width >> first ), Max( 1, height >> first ), levels - first, debugName ) ) {
		return textureHandle_t::NONE;
	}
	texture.samplerSlot = samplers.Acquire( texture.sampler );
	Count( texture.surface, true );
	// a full table leaves the record untouched
	const textureHandle_t handle = table.Add( std::move( texture ) );
	if ( handle == textureHandle_t::NONE ) {
		common->Warning( "d3d12: no room for texture '%s' in the handle table", debugName );
		BurySurface( texture.surface );
		samplers.Release( texture.samplerSlot );
	}
	stateChanges++;
	return handle;
}

void idD3D12TextureStore::Count( const d3d12TextureSurface_t & surface, bool add ) {
	uint64 & total = classBytes[static_cast<size_t>( ClassOf( surface.format ) )];
	if ( add ) {
		bytes += surface.bytes;
		total += surface.bytes;
	} else {
		bytes -= surface.bytes;
		total -= surface.bytes;
	}
}

void idD3D12TextureStore::BurySurface( d3d12TextureSurface_t & surface ) {
	Count( surface, false );
	graveyard.Bury( std::move( surface.resource ) );
	if ( surface.block.size > 0 ) {
		graveyard.Bury( [this, block = surface.block] { heaps.Free( block ); } );
	}
	graveyard.Bury( srvPool, surface.srv );
	graveyard.Bury( rtvPool, surface.rtv );
	surface = {};
}

// A batched barrier points at the state inside the record, so it goes into the list before the record moves.
void idD3D12TextureStore::Destroy( textureHandle_t handle ) {
	const d3d12Texture_t * texture = table.Find( handle );
	if ( texture == nullptr ) {
		return;
	}
	if ( texture->surface.state.pending >= 0 || texture->spare.state.pending >= 0 ) {
		barriers.Flush();
	}
	if ( graph != nullptr ) {
		for ( const d3d12TextureSurface_t * surface : { &texture->surface, &texture->spare } ) {
			if ( surface->resource ) {
				graph->Retire( *surface->resource.Get() );
			}
		}
	}
	d3d12Texture_t dead = table.Remove( handle );
	sampledDestroyed += ( dead.role == textureRole_t::SAMPLED ) ? 1 : 0;
	stateChanges++;
	BurySurface( dead.surface );
	BurySurface( dead.spare );
	samplers.Release( dead.samplerSlot );
}

void idD3D12TextureStore::ChangeSampler( d3d12Texture_t & texture, uint64 packed ) {
	const uint32 old = texture.samplerSlot;
	texture.sampler = packed;
	texture.samplerSlot = samplers.Acquire( packed );
	samplers.Release( old );
}

bool idD3D12TextureStore::IsLinear( textureHandle_t handle ) const {
	const d3d12Texture_t * texture = table.Find( handle );
	return texture != nullptr && texture->surface.Linear();
}

// Swapping surfaces moves their states, which a batched barrier points at: the batch goes into the list first. The
// frame's graph nodes follow the states.
d3d12TextureSurface_t * idD3D12TextureStore::PrepareCopyTarget( textureHandle_t handle, d3d12CopyKind_t copy, int width, int height, d3d12CopyColor_t color ) {
	d3d12Texture_t * texture = table.Find( handle );
	if ( texture == nullptr || width <= 0 || height <= 0 ) {
		return nullptr;
	}
	const bool fits = ( copy == d3d12CopyKind_t::COLOR ) ? ( texture->format.resource == DXGI_FORMAT_R8G8B8A8_UNORM )
														 : ( texture->format.rtv == DXGI_FORMAT_R32_FLOAT );
	if ( texture->kind != textureKind_t::TEX_2D || !fits ) {
		common->Warning( "d3d12: '%s' is no target of a %s copy", texture->name.c_str(), ( copy == d3d12CopyKind_t::COLOR ) ? "colour" : "depth" );
		return nullptr;
	}
	const bool wide = color != d3d12CopyColor_t::BYTES && copy == d3d12CopyKind_t::COLOR;
	const auto matches = [&]( const d3d12TextureSurface_t & surface ) {
		return surface.width == width && surface.height == height && surface.Float() == wide;
	};
	if ( !matches( texture->surface ) ) {
		if ( texture->surface.state.pending >= 0 || texture->spare.state.pending >= 0 ) {
			barriers.Flush();
		}
		const auto follow = [this]( d3d12TextureSurface_t & surface ) {
			if ( graph != nullptr && surface.resource ) {
				graph->Moved( *surface.resource.Get(), surface.state );
			}
		};
		if ( texture->spare.resource && matches( texture->spare ) ) {
			std::swap( texture->surface, texture->spare );
			follow( texture->surface );
			follow( texture->spare );
		} else {
			d3d12TextureSurface_t created;
			d3d12FormatInfo_t format = texture->format;
			if ( wide ) {
				// an RTV for the copy pass of a scene in gamma (idD3D12ScreenCopies::Color)
				format.resource = format.srv = format.rtv = d3d12TargetId_t::HDR_FORMAT;
				format.mapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				format.blockBytes = 8;
			}
			if ( !CreateSurface( created, format, textureKind_t::TEX_2D, width, height, 1, texture->name.c_str() ) ) {
				return nullptr;
			}
			Count( created, true );
			copySurfaces++;
			BurySurface( texture->spare );
			texture->spare = std::move( texture->surface );
			follow( texture->spare );
			texture->surface = std::move( created );
		}
	}
	texture->surface.copy = wide ? color : d3d12CopyColor_t::BYTES; // one float surface serves both encodings
	texture->copiedResized = ( width != Max( 1, texture->opts.width ) || height != Max( 1, texture->opts.height ) );
	texture->uploads.clear(); // level 0 holds no upload now, and the surface may be another one
	stateChanges++;			  // the copy takes the surface out of its read state
	if ( copy == d3d12CopyKind_t::COLOR ) {
		samplerDesc_t sampler = D3D12_UnpackSampler( texture->sampler );
		sampler.filter = samplerFilter_t::LINEAR;
		sampler.address = samplerAddress_t::CLAMP;
		ChangeSampler( *texture, D3D12_PackSampler( sampler ) );
	}
	return &texture->surface;
}

// DXT levels come padded to whole blocks, a cube level under 4 pixels says 4: the copy takes the level's
// own size. A level the resource lacks (numLevels beyond the size) is dropped.
void idD3D12TextureStore::Upload( textureHandle_t handle, int mipLevel, int face, int width, int height, const void * pixels, int pixelPitch ) {
	d3d12Texture_t * texture = table.Find( handle );
	if ( texture == nullptr || pixels == nullptr || width <= 0 || height <= 0 ) {
		return;
	}
	d3d12TextureSurface_t & surface = texture->surface;
	mipLevel -= texture->firstLevel;
	if ( mipLevel < 0 || mipLevel >= surface.levels || face < 0 || face >= surface.faces || surface.Float() ) {
		return; // a float copy has no level of the texture's format
	}
	const d3d12FormatInfo_t & format = texture->format;
	const int levelWidth = Max( 1, surface.width >> mipLevel );
	const int levelHeight = Max( 1, surface.height >> mipLevel );
	const int regionWidth = Min( width, levelWidth );
	const int regionHeight = Min( height, levelHeight );

	const byte * source = static_cast<const byte *>( pixels );
	size_t sourcePitch = static_cast<size_t>( ( pixelPitch > 0 ) ? pixelPitch : width ) * format.sourceBytes;
	if ( format.sourceBlocks ) {
		sourcePitch = static_cast<size_t>( Blocks4( width ) ) * format.sourceBytes;
	}
	if ( format.convert == d3d12Convert_t::DECODE_DXT1 || format.convert == d3d12Convert_t::DECODE_DXT5 ) {
		// the decoder steps whole blocks and strides by its width
		const int decodedWidth = Blocks4( width ) * 4;
		const int decodedHeight = Blocks4( height ) * 4;
		scratch.resize( static_cast<size_t>( decodedWidth ) * decodedHeight * 4 );
		idDxtDecoder decoder;
		if ( format.convert == d3d12Convert_t::DECODE_DXT1 ) {
			decoder.DecompressImageDXT1( source, scratch.data(), decodedWidth, decodedHeight );
		} else {
			decoder.DecompressImageDXT5( source, scratch.data(), decodedWidth, decodedHeight );
		}
		source = scratch.data();
		sourcePitch = static_cast<size_t>( decodedWidth ) * 4;
	}

	if ( recordUploads && texture->uploads.empty() ) {
		texture->uploads.resize( static_cast<size_t>( surface.levels ) * surface.faces );
	}
	const UINT subresource = static_cast<UINT>( mipLevel + face * surface.levels );
	const bool wholeLevel = ( regionWidth == levelWidth && regionHeight == levelHeight );
	const d3d12UploadRecord_t record = CopyRegion( surface, format, subresource, wholeLevel, regionWidth, regionHeight, source, sourcePitch,
		recordUploads );
	if ( recordUploads ) {
		texture->uploads[subresource] = record;
	}
}

// A BC level is copied with the footprint the device gives it (its rows of whole blocks); everything else
// with a footprint of the region. Converted rows go straight into the write-combined staging unless hashed.
d3d12UploadRecord_t idD3D12TextureStore::CopyRegion( d3d12TextureSurface_t & surface, const d3d12FormatInfo_t & format, UINT subresource,
	bool wholeLevel, int width, int height, const byte * source, size_t sourcePitch, bool record ) {
	const size_t rowBytes = static_cast<size_t>( format.compressed ? Blocks4( width ) : width ) * format.blockBytes;
	D3D12_SUBRESOURCE_FOOTPRINT footprint = {};
	UINT rows = 0;
	if ( format.compressed && wholeLevel ) {
		const D3D12_RESOURCE_DESC desc = surface.resource->GetDesc();
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed = {};
		device.Get().GetCopyableFootprints( &desc, subresource, 1, 0, &placed, &rows, nullptr, nullptr );
		footprint = placed.Footprint;
	} else {
		footprint.Format = format.resource;
		footprint.Width = static_cast<UINT>( format.compressed ? Blocks4( width ) * 4 : width );
		footprint.Height = static_cast<UINT>( format.compressed ? Blocks4( height ) * 4 : height );
		footprint.Depth = 1;
		footprint.RowPitch = static_cast<UINT>( AlignUp( rowBytes, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT ) );
		rows = static_cast<UINT>( format.compressed ? Blocks4( height ) : height );
	}
	const std::optional<d3d12UploadSpan_t> span = uploader.Stage( static_cast<uint64>( footprint.RowPitch ) * rows,
		D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT );
	if ( !span ) {
		return {};
	}

	d3d12UploadRecord_t result;
	result.rowBytes = static_cast<uint32>( rowBytes );
	result.rows = rows;
	result.uploaded = record;
	const bool convertRows = ( format.convert == d3d12Convert_t::SWAP_565 );
	if ( convertRows && record ) {
		rowScratch.resize( rowBytes );
	}
	for ( UINT row = 0; row < rows; row++ ) {
		const byte * from = source + row * sourcePitch;
		byte * to = span->cpu + static_cast<size_t>( row ) * footprint.RowPitch;
		if ( !convertRows ) {
			memcpy( to, from, rowBytes );
		} else if ( !record ) {
			SwapRow565( from, to, width );
		} else {
			SwapRow565( from, rowScratch.data(), width );
			memcpy( to, rowScratch.data(), rowBytes );
			from = rowScratch.data();
		}
		if ( record ) {
			result.hash = D3D12_HashBytes( result.hash, std::span( from, rowBytes ) );
		}
	}
	uploader.TextureRegion( *surface.resource.Get(), surface.state, subresource, *span, footprint, rows );
	stateChanges++;
	return result;
}

bool idD3D12TextureStore::SetLevels( textureHandle_t handle, int firstLevel ) {
	d3d12Texture_t * texture = table.Find( handle );
	if ( texture == nullptr || texture->kind != textureKind_t::TEX_2D || texture->role != textureRole_t::SAMPLED || texture->surface.Float() ) {
		return false;
	}
	firstLevel = idMath::ClampInt( 0, texture->allLevels - 1, firstLevel );
	const int oldFirst = texture->firstLevel;
	if ( firstLevel == oldFirst || !texture->surface.resource ) {
		return false;
	}
	d3d12TextureSurface_t created;
	const int width = Max( 1, Max( 1, texture->opts.width ) >> firstLevel );
	const int height = Max( 1, Max( 1, texture->opts.height ) >> firstLevel );
	if ( !CreateSurface( created, texture->format, textureKind_t::TEX_2D, width, height, texture->allLevels - firstLevel, texture->name.c_str(), true ) ) {
		return false;
	}
	Count( created, true );
	if ( texture->surface.state.pending >= 0 ) {
		barriers.Flush();
	}
	// the old surface moves out of the record first: the copies name it where it stays until it is buried
	d3d12TextureSurface_t old = std::move( texture->surface );
	if ( graph != nullptr ) {
		graph->Moved( *old.resource.Get(), old.state );
	}
	texture->surface = std::move( created );
	for ( int level = Max( firstLevel, oldFirst ); level < texture->allLevels; level++ ) {
		uploader.TextureCopy( *texture->surface.resource.Get(), texture->surface.state, static_cast<UINT>( level - firstLevel ), *old.resource.Get(), old.state,
			static_cast<UINT>( level - oldFirst ) );
	}
	if ( !texture->uploads.empty() ) {
		// the records of the copied levels follow them; a new level has none until uploaded
		std::vector<d3d12UploadRecord_t> moved( static_cast<size_t>( texture->surface.levels ) );
		for ( int level = Max( firstLevel, oldFirst ); level < texture->allLevels; level++ ) {
			moved[static_cast<size_t>( level - firstLevel )] = texture->uploads[static_cast<size_t>( level - oldFirst )];
		}
		texture->uploads = std::move( moved );
	}
	BurySurface( old );
	texture->firstLevel = firstLevel;
	levelChanges++;
	stateChanges++;
	return true;
}

void idD3D12TextureStore::SetSampler( textureHandle_t handle, const samplerDesc_t & sampler ) {
	if ( d3d12Texture_t * texture = table.Find( handle ) ) {
		ChangeSampler( *texture, D3D12_PackSampler( sampler ) );
	}
}

textureHandle_t idD3D12TextureStore::FindByName( const char * name ) {
	textureHandle_t found = textureHandle_t::NONE;
	table.ForEach( [&]( textureHandle_t handle, const d3d12Texture_t & texture ) {
		if ( found == textureHandle_t::NONE && texture.name.Icmp( name ) == 0 ) {
			found = handle;
		}
	} );
	return found;
}

d3d12Descriptor_t idD3D12TextureStore::SampledView( textureHandle_t handle, textureKind_t kind ) {
	const d3d12Texture_t * texture = table.Find( handle );
	return ( texture != nullptr && texture->kind == kind && !texture->IncompleteCopy() ) ? texture->surface.srv : Fallback( kind );
}

// GL_TEXTURE_MAX_LEVEL is numLevels - 1, and glCopyTexImage2D redefines level 0 only.
bool d3d12Texture_t::IncompleteCopy() const {
	if ( !copiedResized || opts.numLevels <= 1 ) {
		return false;
	}
	const samplerFilter_t filter = D3D12_UnpackSampler( sampler ).filter;
	return filter == samplerFilter_t::LINEAR_MIP_NEAREST || filter == samplerFilter_t::LINEAR_MIP_LINEAR;
}

void idD3D12TextureStore::MakeReadable( textureHandle_t handle ) {
	if ( d3d12Texture_t * texture = table.Find( handle ) ) {
		barriers.Transition( *texture->surface.resource.Get(), texture->surface.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE );
	}
}

// A texture no pass of the frame names keeps the state it has until the pass that samples it records; the graph keeps
// a pass that takes it out of that state in its place among the others (sampledUnnamed).
std::optional<d3d12GraphRead_t> idD3D12TextureStore::Read( textureHandle_t handle ) {
	d3d12Texture_t * texture = table.Find( handle );
	if ( texture == nullptr ) {
		return std::nullopt;
	}
	d3d12TextureSurface_t & surface = texture->surface;
	ID3D12Resource & resource = *surface.resource.Get();
	if ( graph != nullptr && !graph->Names( resource ) && barriers.Current( surface.state ) == D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE ) {
		return std::nullopt;
	}
	return d3d12GraphRead_t{ "texture", { &resource, &surface.state, surface.srv } };
}

// Shared code destroys its images before the backend; the fallbacks and the rest die here.
void idD3D12TextureStore::DestroyAll() {
	if ( table.Num() > 0 ) {
		common->DPrintf( "d3d12: %d textures still alive at shutdown\n", table.Num() );
	}
	table.ForEach( [this]( textureHandle_t, const d3d12Texture_t & texture ) { samplers.Release( texture.samplerSlot ); } );
	table.Clear();
	fallbacks = {};
	bytes = 0;
	classBytes = {};
}

void idD3D12TextureStore::DestroyHeaps() {
	heaps.DestroyAll();
}

idD3D12TextureCheck::idD3D12TextureCheck( const idD3D12Device & owner, idD3D12Submitter & submit, idD3D12Barriers & batch, idD3D12Graveyard & graves ) : device( owner ),
																																						 submitter( submit ),
																																						 barriers( batch ),
																																						 graveyard( graves ) {
}

d3d12TextureCheckResult_t idD3D12TextureCheck::Run( idD3D12TextureStore & store ) {
	d3d12TextureCheckResult_t result;
	used = 0;
	pending.clear();
	store.NoteStateChange(); // the readbacks leave what they read in COPY_SOURCE
	store.ForEach( [&]( textureHandle_t, d3d12Texture_t & texture ) {
		result.textures++;
		bool recorded = false;
		for ( UINT subresource = 0; subresource < texture.uploads.size(); subresource++ ) {
			const d3d12UploadRecord_t & record = texture.uploads[subresource];
			if ( !record.uploaded || device.IsLost() ) {
				continue;
			}
			recorded = true;
			const D3D12_RESOURCE_DESC desc = texture.surface.resource->GetDesc();
			D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed = {};
			UINT64 total = 0;
			device.Get().GetCopyableFootprints( &desc, subresource, 1, 0, &placed, nullptr, nullptr, &total );
			uint64 offset = AlignUp( used, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT );
			if ( offset + total > size ) {
				if ( !pending.empty() ) {
					Compare( result );
				}
				offset = 0;
			}
			if ( total > size ) {
				graveyard.Bury( std::move( buffer ) );
				size = Max( BATCH, total );
				buffer = D3D12_CreateBuffer( device, D3D12_HEAP_TYPE_READBACK, size, D3D12_RESOURCE_STATE_COPY_DEST, L"doom3 texture check readback" );
			}
			if ( !buffer ) {
				size = 0;
				continue;
			}
			placed.Offset = offset;
			const idD3D12BarrierSource scope( barriers, d3d12BarrierSource_t::COPIES );
			barriers.Transition( *texture.surface.resource.Get(), texture.surface.state, D3D12_RESOURCE_STATE_COPY_SOURCE );
			barriers.Flush();
			D3D12_TEXTURE_COPY_LOCATION destination = {};
			destination.pResource = buffer.Get();
			destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			destination.PlacedFootprint = placed;
			D3D12_TEXTURE_COPY_LOCATION source = {};
			source.pResource = texture.surface.resource.Get();
			source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			source.SubresourceIndex = subresource;
			submitter.List().CopyTextureRegion( &destination, 0, 0, 0, &source, nullptr );
			pending.push_back( { &texture, subresource, offset, placed.Footprint.RowPitch, record } );
			used = offset + total;
			result.subresources++;
			result.bytes += total;
		}
		result.unrecorded += recorded ? 0 : 1;
	} );
	if ( !pending.empty() ) {
		Compare( result );
	}
	graveyard.Bury( std::move( buffer ) );
	size = 0;
	common->Printf( "d3d12 checkImages: %d textures (%d without recorded uploads), %d subresources, %.1f MB read back: %d mismatches\n",
		result.textures, result.unrecorded, result.subresources, static_cast<double>( result.bytes ) / ( 1024.0 * 1024.0 ), result.mismatches );
	return result;
}

void idD3D12TextureCheck::Compare( d3d12TextureCheckResult_t & result ) {
	submitter.WaitIdle();
	const D3D12_RANGE everything = { 0, static_cast<SIZE_T>( used ) };
	void * mapped = nullptr;
	if ( !buffer || !device.Check( buffer->Map( 0, &everything, &mapped ), "Map (texture check readback)" ) ) {
		pending.clear();
		used = 0;
		return;
	}
	for ( const pending_t & read : pending ) {
		const byte * rows = static_cast<const byte *>( mapped ) + read.offset;
		uint64 hash = D3D12_HASH_SEED;
		for ( uint32 row = 0; row < read.expected.rows; row++ ) {
			hash = D3D12_HashBytes( hash, std::span( rows + static_cast<size_t>( row ) * read.rowPitch, read.expected.rowBytes ) );
		}
		if ( hash != read.expected.hash ) {
			const d3d12TextureSurface_t & surface = read.texture->surface;
			result.mismatches++;
			common->Printf( "d3d12 checkImages: mismatch in '%s' level %u face %u (%s, %d x %d, %u levels)\n", read.texture->name.c_str(),
				read.subresource % static_cast<UINT>( surface.levels ), read.subresource / static_cast<UINT>( surface.levels ),
				FormatName( read.texture->opts.format ), surface.width, surface.height, static_cast<unsigned>( surface.levels ) );
		}
	}
	const D3D12_RANGE nothingWritten = { 0, 0 };
	buffer->Unmap( 0, &nothingWritten );
	pending.clear();
	used = 0;
}
