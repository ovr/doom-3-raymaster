// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

/*
	R15 on the GPU: what a ray of the GPU scene hits. Everything is read through ResourceDescriptorHeap:

	  TLAS        InstanceID the instance's first geometry record, InstanceIndex its row of the instance table,
	              GeometryIndex the record after the first; mask bit 0 rays that see, bit 1 shadow rays, bit 2
	              the shadow rays of a local surface (RtShadowMask); the front face is the side Doom 3 draws,
	              and only a two-sided geometry is hit from behind: an instance holds two-sided geometries
	              only (it culls nothing) or none
	  records     GpuScene.h's gpuSceneGeometry_t, 32 bytes, which names its material
	  materials   gpuSceneMaterial_t, 336 bytes; textures[] are SRV indices of 2D views
	  instances   d3d12RtInstance_t, 16 bytes: first record, count, the bytes of its skinned vertices, scene instance
	  vertices    idDrawVert, 32 bytes: xyz, st as halves, normal and tangent as bytes, two colours; a skinned
	              geometry's are R26's of the frame (internal/skin.hlsl), 64 bytes, normal and tangent as floats;
	              of the static buffer, or the frame's (RT_GEO_FRAME_VERTS, R27)
	  indexes     32-bit, from the geometry's first vertex, of the static buffer or the frame's

	A geometry the BLAS holds not opaque is perforated, alpha-tested as the depth pass tests it (alpha texture times
	the stage's colour alpha against the reference), or casts no shadow: the rays that see take it whole, the shadow
	rays (RtOccluded) skip it. Heap indices that differ between lanes go through NonUniformResourceIndex.
*/

#ifndef RAYTRACING_HLSLI
#define RAYTRACING_HLSLI

#include "ycocg.hlsli"

static const uint RT_GEO_OPAQUE = 1u << 0;
static const uint RT_GEO_SKINNED = 1u << 1;
static const uint RT_GEO_TWO_SIDED = 1u << 2;
static const uint RT_GEO_NO_SHADING = 1u << 3;
static const uint RT_GEO_CASTS_SHADOW = 1u << 4;
static const uint RT_GEO_NO_SELF_SHADOW = 1u << 5;
static const uint RT_GEO_FRAME_VERTS = 1u << 7;
static const uint RT_GEO_FRAME_INDEXES = 1u << 8;
#if RT_PBR
// RT_PBR=1: the passes of a scene that holds a material with maps of its own; without it the text of before
static const uint RT_MAT_ROUGHNESS = 1u << 0;
static const uint RT_MAT_METALNESS = 1u << 1;
static const uint RT_MAT_DIFFUSE_RGB = 1u << 9;
#endif

// gpuSceneTexture_t
static const uint RT_TEXTURE_DIFFUSE = 0;
static const uint RT_TEXTURE_BUMP = 1;
static const uint RT_TEXTURE_SPECULAR = 2;
static const uint RT_TEXTURE_EMISSIVE = 3;
static const uint RT_TEXTURE_ALPHA = 4;
static const uint RT_TEXTURES = 5;

static const uint RT_MASK_VISIBLE = 1u << 0;
static const uint RT_MASK_SHADOW = 1u << 1;
static const uint RT_MASK_SHADOW_GLOBAL = 1u << 2;
static const uint RT_NOT_SKINNED = 0xFFFFFFFF;
static const uint RT_GEOMETRY_BYTES = 32;
static const uint RT_MATERIAL_BYTES = 336;
static const uint RT_INSTANCE_BYTES = 16;
static const uint RT_VERTEX_BYTES = 32;
static const uint RT_SKINNED_VERTEX_BYTES = 64; // R26: SKINNED_VERT_BYTES, the normal and the tangent as floats

// The heap indices of what a hit reads.
struct RtHeap {
	uint tlas;
	uint records;
	uint materials;
	uint instances;
	uint vertices;		// the static vertex buffer
	uint indexes;		// the static index buffer
	uint skinned;		// the frame's skinned vertices
	uint frameVertices;	// the frame's vertex cache (R27)
	uint frameIndexes;
};

struct RtGeometry {
	uint	vertexOffset;
	uint	indexOffset;
	uint	numIndexes;
	uint	numVerts;
	uint	flags;
	uint	skinnedOffset;
	uint	textures[RT_TEXTURES];
#if RT_PBR
	uint	materialFlags;
	uint	roughnessMap;		// RT_MAT_ROUGHNESS, RT_MAT_METALNESS: masks in the green channel, laid as the diffuse map
	uint	metalnessMap;
#endif
	float4	colors[3];			// diffuse, specular, emissive
	float4	matrices[RT_TEXTURES][2];	// the S and T rows of each texture's stage matrix
	float4	alphaTest;			// x the reference, y the alpha stage's colour alpha
};

struct RtInstance {
	uint	firstGeometry;
	uint	numGeometries;
	uint	skinnedOffset;
	uint	sceneInstance;
};

RtGeometry RtLoadGeometry( RtHeap heap, uint index ) {
	ByteAddressBuffer records = ResourceDescriptorHeap[heap.records];
	ByteAddressBuffer materials = ResourceDescriptorHeap[heap.materials];
	const uint at = index * RT_GEOMETRY_BYTES;
	RtGeometry g;
	const uint4 head = records.Load4( at );
	const uint3 flags = records.Load3( at + 16 );
	const uint m = flags.z * RT_MATERIAL_BYTES;
	const uint4 textures = materials.Load4( m + 16 );
	g.vertexOffset = head.x;
	g.indexOffset = head.y;
	g.numIndexes = head.z;
	g.numVerts = head.w;
	g.flags = flags.x;
	g.skinnedOffset = flags.y;
	g.textures[0] = textures.x;
	g.textures[1] = textures.y;
	g.textures[2] = textures.z;
	g.textures[3] = textures.w;
	g.textures[4] = materials.Load( m + 32 );
#if RT_PBR
	g.materialFlags = materials.Load( m );
	const uint2 masks = materials.Load2( m + 36 );
	g.roughnessMap = masks.x;
	g.metalnessMap = masks.y;
#endif
	[unroll]
	for ( uint c = 0; c < 3; c++ ) {
		g.colors[c] = asfloat( materials.Load4( m + 112 + c * 16 ) );
	}
	[unroll]
	for ( uint t = 0; t < RT_TEXTURES; t++ ) {
		g.matrices[t][0] = asfloat( materials.Load4( m + 160 + t * 32 ) );
		g.matrices[t][1] = asfloat( materials.Load4( m + 176 + t * 32 ) );
	}
	g.alphaTest = asfloat( materials.Load4( m + 320 ) );
	return g;
}

RtInstance RtLoadInstance( RtHeap heap, uint index ) {
	ByteAddressBuffer table = ResourceDescriptorHeap[heap.instances];
	const uint4 row = table.Load4( index * RT_INSTANCE_BYTES );
	RtInstance instance;
	instance.firstGeometry = row.x;
	instance.numGeometries = row.y;
	instance.skinnedOffset = row.z;
	instance.sceneInstance = row.w;
	return instance;
}

// VERTEX_BYTE_TO_FLOAT per component.
float3 RtDecodeDirection( uint packed ) {
	return float3( packed & 0xFF, ( packed >> 8 ) & 0xFF, ( packed >> 16 ) & 0xFF ) * ( 2.0 / 255.0 ) - 1.0;
}

// id's dot4: a texture coordinate is ( s, t, 0, 1 ) against a stage matrix row.
float RtDot4( float2 st, float4 row ) {
	return dot( float4( st, 0.0, 1.0 ), row );
}

// The tangent's sign in its fourth byte, as interaction.hlsl reads it.
float RtDecodeSign( uint packed ) {
	return float( packed >> 24 ) * ( 2.0 / 255.0 ) - 1.0;
}

// The hit point of a triangle: world space, the normals toward what Doom 3 shades; the object space of the
// interactions, whose vectors are the vertices' interpolated and not normalized, as the vertex program passes them.
struct RtSurface {
	float3	position;
	float3	normal;			// the interpolated vertex normal
	float3	faceNormal;		// the triangle's plane, toward the side Doom 3 draws
	float3	weights;		// the barycentric weights of the three vertices
	float2	st[3];			// the vertices' texture coordinates
	float	worldArea;		// of the triangle
	float3	objectPosition;
	float3	objectNormal;
	float3	objectTangent;
	float3	objectBinormal;
};

RtSurface RtSurfaceOf( RtHeap heap, RtGeometry g, uint instanceIndex, uint primitive, float2 barycentrics, float3x4 objectToWorld,
	float3x4 worldToObject ) {
	uint vertexBase = g.vertexOffset;
	uint vertexSrv = ( g.flags & RT_GEO_FRAME_VERTS ) != 0 ? heap.frameVertices : heap.vertices;
	const bool skinned = ( g.flags & RT_GEO_SKINNED ) != 0;
	if ( skinned ) {
		vertexBase = RtLoadInstance( heap, instanceIndex ).skinnedOffset + g.skinnedOffset;
		vertexSrv = heap.skinned;
	}
	ByteAddressBuffer vertices = ResourceDescriptorHeap[NonUniformResourceIndex( vertexSrv )];
	ByteAddressBuffer indexes = ResourceDescriptorHeap[NonUniformResourceIndex( ( g.flags & RT_GEO_FRAME_INDEXES ) != 0 ? heap.frameIndexes : heap.indexes )];

	RtSurface s;
	s.weights = float3( 1.0 - barycentrics.x - barycentrics.y, barycentrics.x, barycentrics.y );
	float3 object[3];
	float3 world[3];
	s.objectNormal = float3( 0.0, 0.0, 0.0 );
	s.objectTangent = float3( 0.0, 0.0, 0.0 );
	s.objectBinormal = float3( 0.0, 0.0, 0.0 );
	const uint3 corners = indexes.Load3( g.indexOffset + primitive * 12 );
	[unroll]
	for ( uint i = 0; i < 3; i++ ) {
		const uint at = vertexBase + corners[i] * ( skinned ? RT_SKINNED_VERTEX_BYTES : RT_VERTEX_BYTES );
		const uint4 head = vertices.Load4( at );
		object[i] = asfloat( head.xyz );
		world[i] = mul( objectToWorld, float4( object[i], 1.0 ) );
		s.st[i] = float2( f16tof32( head.w & 0xFFFF ), f16tof32( head.w >> 16 ) );
		float3 normal;
		float3 tangent;
		float sign;
		if ( skinned ) {
			normal = asfloat( vertices.Load3( at + 16 ) ) * 2.0 - 1.0;
			const float4 encoded = asfloat( vertices.Load4( at + 32 ) );
			tangent = encoded.xyz * 2.0 - 1.0;
			sign = encoded.w * 2.0 - 1.0;
		} else {
			const uint2 frame = vertices.Load2( at + 16 );
			normal = RtDecodeDirection( frame.x );
			tangent = RtDecodeDirection( frame.y );
			sign = RtDecodeSign( frame.y );
		}
		s.objectNormal += normal * s.weights[i];
		s.objectTangent += tangent * s.weights[i];
		s.objectBinormal += cross( normal, tangent ) * sign * s.weights[i];
	}
	s.objectPosition = object[0] * s.weights.x + object[1] * s.weights.y + object[2] * s.weights.z;
	s.position = world[0] * s.weights.x + world[1] * s.weights.y + world[2] * s.weights.z;
	// mul( n, worldToObject ): the inverse transpose. The plane of idPlane::FromPoints, ( v0 - v1 ) x ( v2 - v1 ), in
	// object space as DXR's facing is, so a mirroring transform keeps the side
	s.normal = normalize( mul( s.objectNormal, (float3x3)worldToObject ) );
	s.faceNormal = normalize( mul( cross( object[0] - object[1], object[2] - object[1] ), (float3x3)worldToObject ) );
	s.worldArea = 0.5 * length( cross( world[1] - world[0], world[2] - world[0] ) );
	return s;
}

// A vertex's coordinates of the texture in slot, through its stage matrix.
float2 RtVertexTexCoord( RtGeometry g, uint slot, float2 st ) {
	return float2( RtDot4( st, g.matrices[slot][0] ), RtDot4( st, g.matrices[slot][1] ) );
}

float2 RtTexCoord( RtGeometry g, uint slot, RtSurface s ) {
	return RtVertexTexCoord( g, slot, s.st[0] ) * s.weights.x + RtVertexTexCoord( g, slot, s.st[1] ) * s.weights.y
		+ RtVertexTexCoord( g, slot, s.st[2] ) * s.weights.z;
}

// The level of a texture sampled at the hit: texels per world unit of the triangle in this texture's coordinates,
// times footprint, the world units one pixel covers there.
float4 RtSample( RtGeometry g, uint slot, RtSurface s, float footprint, uint samplerIndex ) {
	Texture2D<float4> image = ResourceDescriptorHeap[NonUniformResourceIndex( g.textures[slot] )];
	SamplerState linearSampler = SamplerDescriptorHeap[samplerIndex];
	float2 uv[3];
	[unroll]
	for ( uint i = 0; i < 3; i++ ) {
		uv[i] = RtVertexTexCoord( g, slot, s.st[i] );
	}
	const float2 at = uv[0] * s.weights.x + uv[1] * s.weights.y + uv[2] * s.weights.z;
	uint width, height, levels;
	image.GetDimensions( 0, width, height, levels );
	const float2 d1 = uv[1] - uv[0];
	const float2 d2 = uv[2] - uv[0];
	const float uvArea = 0.5 * abs( d1.x * d2.y - d1.y * d2.x );
	const float texelsPerUnit = sqrt( uvArea * float( width ) * float( height ) / max( s.worldArea, 1e-12 ) );
	const float level = log2( max( footprint * texelsPerUnit, 1e-8 ) );
	return image.SampleLevel( linearSampler, at, level );
}

#if RT_PBR
// RtSample of a mask the record names beside its stage textures.
float RtSampleMask( RtGeometry g, uint view, RtSurface s, float footprint, uint samplerIndex ) {
	g.textures[RT_TEXTURE_DIFFUSE] = view;
	return RtSample( g, RT_TEXTURE_DIFFUSE, s, footprint, samplerIndex ).g;
}
#endif

// footprint: world units of a pixel across the surface, the cone's width stretched by the incidence (at most 4x).
float RtFootprint( float t, float pixelSpread, float3 direction, float3 faceNormal ) {
	return t * pixelSpread / max( abs( dot( direction, faceNormal ) ), 0.25 );
}

// The diffuse map's sample as RGB; a scene with an RGB diffuse takes the RT_PBR passes.
float3 RtDiffuseMap( RtGeometry g, RtSurface s, float footprint, uint samplerIndex ) {
	const float4 texel = RtSample( g, RT_TEXTURE_DIFFUSE, s, footprint, samplerIndex );
#if RT_PBR
	return DiffuseColor( texel, ( g.materialFlags & RT_MAT_DIFFUSE_RGB ) != 0 );
#else
	return ConvertYCoCgToRGB( texel );
#endif
}

// The diffuse as interaction.hlsl reads it, times its stage's colour; in gamma, as the texture.
float3 RtDiffuse( RtGeometry g, RtSurface s, float footprint, uint samplerIndex ) {
	return RtDiffuseMap( g, s, footprint, samplerIndex ) * g.colors[0].rgb;
}

// A candidate the BLAS holds not opaque, as the ray sees it: whole, or alpha-tested; for a shadow ray nothing that
// casts no shadow. The side is the instance's and the ray's business: the traversal has culled it.
bool RtCandidatePasses( RtHeap heap, uint record, uint instanceIndex, uint primitive, float2 barycentrics,
	float3x4 objectToWorld, float3x4 worldToObject, float t, float pixelSpread, float3 direction, uint samplerIndex, bool shadow ) {
	const RtGeometry g = RtLoadGeometry( heap, record );
	if ( shadow && ( g.flags & RT_GEO_CASTS_SHADOW ) == 0 ) {
		return false;
	}
	if ( ( g.flags & RT_GEO_OPAQUE ) != 0 ) {
		return true;
	}
	const RtSurface s = RtSurfaceOf( heap, g, instanceIndex, primitive, barycentrics, objectToWorld, worldToObject );
	const float alpha = RtSample( g, RT_TEXTURE_ALPHA, s, RtFootprint( t, pixelSpread, direction, s.faceNormal ), samplerIndex ).a;
	return alpha * g.alphaTest.y >= g.alphaTest.x;
}

struct RtHit {
	bool		hit;
	float		t;
	uint		instanceId;		// the instance's first record
	uint		instanceIndex;	// its row of the instance table
	uint		record;			// instanceId + GeometryIndex
	uint		primitive;
	float2		barycentrics;
	bool		frontFace;		// the side Doom 3 draws
	float3x4	objectToWorld;
	float3x4	worldToObject;
};

// The nearest hit of instances in mask, perforated geometry alpha-tested; pixelSpread: radians per pixel of the cone.
RtHit RtTrace( RtHeap heap, RayDesc ray, uint mask, float pixelSpread, uint samplerIndex ) {
	RaytracingAccelerationStructure tlas = ResourceDescriptorHeap[heap.tlas];
	// AMD's driver gives a committed non-opaque hit the candidate's t plus TMin (Gpu_RtHit): the query starts at
	// TMin from there with a TMin of 0, and t counts from the ray's origin again after it
	const float start = ray.TMin;
	RayDesc from = ray;
	from.Origin = ray.Origin + ray.Direction * start;
	from.TMin = 0.0;
	from.TMax = ray.TMax - start;
	// back faces are culled as the raster culls them; an instance of two-sided geometry culls nothing
	RayQuery<RAY_FLAG_CULL_BACK_FACING_TRIANGLES> query;
	query.TraceRayInline( tlas, RAY_FLAG_NONE, mask, from );
	while ( query.Proceed() ) {
		if ( query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE
			&& RtCandidatePasses( heap, query.CandidateInstanceID() + query.CandidateGeometryIndex(), query.CandidateInstanceIndex(),
				query.CandidatePrimitiveIndex(), query.CandidateTriangleBarycentrics(),
				query.CandidateObjectToWorld3x4(), query.CandidateWorldToObject3x4(), start + query.CandidateTriangleRayT(),
				pixelSpread, ray.Direction, samplerIndex, false ) ) {
			query.CommitNonOpaqueTriangleHit();
		}
	}
	RtHit hit = (RtHit)0;
	hit.hit = query.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
	hit.t = ray.TMax;
	// the committed hit only once there is one: AMD's query that met no instance (an empty TLAS) reads it at address 0
	if ( hit.hit ) {
		hit.t = start + query.CommittedRayT();
		hit.instanceId = query.CommittedInstanceID();
		hit.instanceIndex = query.CommittedInstanceIndex();
		hit.record = query.CommittedInstanceID() + query.CommittedGeometryIndex();
		hit.primitive = query.CommittedPrimitiveIndex();
		hit.barycentrics = query.CommittedTriangleBarycentrics();
		hit.frontFace = query.CommittedTriangleFrontFace();
		hit.objectToWorld = query.CommittedObjectToWorld3x4();
		hit.worldToObject = query.CommittedWorldToObject3x4();
	}
	return hit;
}

// RtTrace that meets back faces too: hit.frontFace tells the side (R32's probes find the walls they stand in).
RtHit RtTraceSides( RtHeap heap, RayDesc ray, uint mask, float pixelSpread, uint samplerIndex ) {
	RaytracingAccelerationStructure tlas = ResourceDescriptorHeap[heap.tlas];
	// AMD's driver gives a committed non-opaque hit the candidate's t plus TMin (Gpu_RtHit): the query starts at
	// TMin from there with a TMin of 0, and t counts from the ray's origin again after it
	const float start = ray.TMin;
	RayDesc from = ray;
	from.Origin = ray.Origin + ray.Direction * start;
	from.TMin = 0.0;
	from.TMax = ray.TMax - start;
	RayQuery<RAY_FLAG_NONE> query;
	query.TraceRayInline( tlas, RAY_FLAG_NONE, mask, from );
	while ( query.Proceed() ) {
		if ( query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE
			&& RtCandidatePasses( heap, query.CandidateInstanceID() + query.CandidateGeometryIndex(), query.CandidateInstanceIndex(),
				query.CandidatePrimitiveIndex(), query.CandidateTriangleBarycentrics(),
				query.CandidateObjectToWorld3x4(), query.CandidateWorldToObject3x4(), start + query.CandidateTriangleRayT(),
				pixelSpread, ray.Direction, samplerIndex, false ) ) {
			query.CommitNonOpaqueTriangleHit();
		}
	}
	RtHit hit = (RtHit)0;
	hit.hit = query.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
	hit.t = ray.TMax;
	// the committed hit only once there is one: AMD's query that met no instance (an empty TLAS) reads it at address 0
	if ( hit.hit ) {
		hit.t = start + query.CommittedRayT();
		hit.instanceId = query.CommittedInstanceID();
		hit.instanceIndex = query.CommittedInstanceIndex();
		hit.record = query.CommittedInstanceID() + query.CommittedGeometryIndex();
		hit.primitive = query.CommittedPrimitiveIndex();
		hit.barycentrics = query.CommittedTriangleBarycentrics();
		hit.frontFace = query.CommittedTriangleFrontFace();
		hit.objectToWorld = query.CommittedObjectToWorld3x4();
		hit.worldToObject = query.CommittedWorldToObject3x4();
	}
	return hit;
}

// The casters whose shadows fall on a surface: all of them, but on a local one (MF_NOSELFSHADOW) only those that are
// not local, as id's stencil shadows drew the local interactions before the local shadows.
uint RtShadowMask( uint geometryFlags ) {
	return ( ( geometryFlags & RT_GEO_NO_SELF_SHADOW ) != 0 ) ? RT_MASK_SHADOW_GLOBAL : RT_MASK_SHADOW;
}

// Whether a caster lies within tMax along a ray toward a light. A stencil volume comes from the triangles that face
// away from the light: the ray meets those from the front, so it culls back faces; any hit ends the search.
// footprint: the world units of a pixel at the origin, for the alpha's level. mask: RtShadowMask of the origin's surface.
bool RtOccluded( RtHeap heap, float3 origin, float3 direction, float tMax, float footprint, uint samplerIndex, uint mask ) {
	RaytracingAccelerationStructure tlas = ResourceDescriptorHeap[heap.tlas];
	RayDesc ray;
	ray.Origin = origin;
	ray.Direction = direction;
	ray.TMin = 0.0;
	ray.TMax = tMax;
	RayQuery<RAY_FLAG_CULL_BACK_FACING_TRIANGLES | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
	query.TraceRayInline( tlas, RAY_FLAG_NONE, mask, ray );
	while ( query.Proceed() ) {
		// a cone of the footprint's width all along: the level stays the origin's
		if ( query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE
			&& RtCandidatePasses( heap, query.CandidateInstanceID() + query.CandidateGeometryIndex(), query.CandidateInstanceIndex(),
				query.CandidatePrimitiveIndex(), query.CandidateTriangleBarycentrics(),
				query.CandidateObjectToWorld3x4(), query.CandidateWorldToObject3x4(), 1.0, footprint, direction, samplerIndex, true ) ) {
			query.CommitNonOpaqueTriangleHit();
		}
	}
	return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}

// RtOccluded's caster nearest to the origin: false where none stands within tMax, else t its distance.
bool RtNearestOccluder( RtHeap heap, float3 origin, float3 direction, float tMax, float footprint, uint samplerIndex, uint mask, out float t ) {
	RaytracingAccelerationStructure tlas = ResourceDescriptorHeap[heap.tlas];
	RayDesc ray;
	ray.Origin = origin;
	ray.Direction = direction;
	ray.TMin = 0.0;
	ray.TMax = tMax;
	RayQuery<RAY_FLAG_CULL_BACK_FACING_TRIANGLES> query;
	query.TraceRayInline( tlas, RAY_FLAG_NONE, mask, ray );
	while ( query.Proceed() ) {
		if ( query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE
			&& RtCandidatePasses( heap, query.CandidateInstanceID() + query.CandidateGeometryIndex(), query.CandidateInstanceIndex(),
				query.CandidatePrimitiveIndex(), query.CandidateTriangleBarycentrics(),
				query.CandidateObjectToWorld3x4(), query.CandidateWorldToObject3x4(), 1.0, footprint, direction, samplerIndex, true ) ) {
			query.CommitNonOpaqueTriangleHit();
		}
	}
	const bool hit = query.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
	t = hit ? query.CommittedRayT() : tMax;		// as RtTrace: nothing committed is read
	return hit;
}

// The ray from a point of a surface to a point of a light's disk, which faces it. side: the surface's plane toward
// where it is seen from. disk: the point on the disk, RtDisk's times the radius. False: the point lies in the disk.
struct RtDiskRay {
	float3 origin;
	float3 direction;
	float reach;			// the distance to the disk's point
};

bool RtDiskRayOf( float3 position, float3 side, float3 lightOrigin, float radius, float2 disk, float footprint, out RtDiskRay diskRay ) {
	diskRay = ( RtDiskRay )0;
	const float3 toLight = lightOrigin - position;
	const float range = length( toLight );
	if ( range <= radius ) {
		return false;
	}
	const float3 axis = toLight / range;
	const float3 other = ( abs( axis.z ) < 0.9 ) ? float3( 0.0, 0.0, 1.0 ) : float3( 1.0, 0.0, 0.0 );
	const float3 right = normalize( cross( other, axis ) );
	const float3 up = cross( axis, right );
	float3 spread = right * disk.x + up * disk.y;
	// a surface that faces the light sees its whole disk: a point behind the surface's plane becomes the one across
	if ( dot( toLight, side ) > 0.0 && dot( toLight + spread, side ) <= 0.0 ) {
		spread = -spread;
	}
	const float3 emitter = lightOrigin + spread;
	// Off the surface on that side, further where a pixel covers more of it. Toward a point behind the surface the
	// ray comes back through the surface's own point, so the surface stops it and not what lies beside its edge.
	const float3 aim = normalize( emitter - position );
	const float lift = 0.02 + 0.1 * footprint;
	const float rise = dot( aim, side );
	const float3 origin = ( rise > 0.0 ) ? position + side * lift : position - aim * ( lift / max( -rise, 0.05 ) );
	const float3 path = emitter - origin;
	diskRay.origin = origin;
	diskRay.reach = length( path );
	diskRay.direction = path / diskRay.reach;
	return diskRay.reach > radius;
}

// Whether a caster stands between a point of a surface and a point of a light's disk (RtDiskRayOf). The ray ends a
// radius short of the disk, so what a lamp is mounted on does not shadow it.
bool RtDiskOccluded( RtHeap heap, float3 position, float3 side, float3 lightOrigin, float radius, float2 disk, float footprint, uint samplerIndex,
	uint mask ) {
	RtDiskRay diskRay;
	return RtDiskRayOf( position, side, lightOrigin, radius, disk, footprint, diskRay )
		&& RtOccluded( heap, diskRay.origin, diskRay.direction, diskRay.reach - radius, footprint, samplerIndex, mask );
}

// RtDiskOccluded's caster nearest to the surface, for NRD's penumbra: occluder its distance, emitter the disk point's.
bool RtDiskOccluder( RtHeap heap, float3 position, float3 side, float3 lightOrigin, float radius, float2 disk, float footprint, uint samplerIndex,
	uint mask, out float occluder, out float emitter ) {
	RtDiskRay diskRay;
	occluder = 0.0;
	const bool aims = RtDiskRayOf( position, side, lightOrigin, radius, disk, footprint, diskRay );
	emitter = diskRay.reach;
	return aims && RtNearestOccluder( heap, diskRay.origin, diskRay.direction, diskRay.reach - radius, footprint, samplerIndex, mask, occluder );
}

#endif
