/*
===============================================================================

	Engine stubs for idlibTests

	idLib references a few engine globals. The tests don't start the engine,
	so the systems are NULL and only the functions idLib really calls are
	implemented.

===============================================================================
*/

#pragma hdrstop
#include "../idlib/precompiled.h"

#include <windows.h>

idCommon *		common = NULL;
idCVarSystem *	cvarSystem = NULL;
idFileSystem *	fileSystem = NULL;

// cvars constructed before the cvar system exists link themselves into this list
idCVar *		idCVar::staticVars = NULL;

int Sys_Milliseconds() {
	static DWORD start = timeGetTime();
	return (int)( timeGetTime() - start );
}

uint64 Sys_Microseconds() {
	static LARGE_INTEGER frequency = { 0 };
	if ( frequency.QuadPart == 0 ) {
		QueryPerformanceFrequency( &frequency );
	}
	LARGE_INTEGER counter;
	QueryPerformanceCounter( &counter );
	return (uint64)( counter.QuadPart * 1000000 / frequency.QuadPart );
}

void Sys_CPUCount( int & numLogicalCPUCores, int & numPhysicalCPUCores, int & numCPUPackages ) {
	SYSTEM_INFO info;
	GetSystemInfo( &info );
	numLogicalCPUCores = info.dwNumberOfProcessors;
	numPhysicalCPUCores = info.dwNumberOfProcessors;
	numCPUPackages = 1;
}

// A thread of idSysThread asks idLib::sys for the processor and sets FTZ/DAZ as the game's threads do;
// nothing else of it is called.
class idSysTestStub final : public idSys {
public:
	void			DebugPrintf( const char *, ... ) override {}
	void			DebugVPrintf( const char *, va_list ) override {}

	double			GetClockTicks() override { return 0.0; }
	double			ClockTicksPerSecond() override { return 1.0; }
	cpuid_t			GetProcessorId() override { return (cpuid_t)( CPUID_SSE | CPUID_SSE2 | CPUID_FTZ | CPUID_DAZ ); }
	const char *	GetProcessorString() override { return "test"; }
	void			FPU_SetFTZ( bool enable ) override { _mm_setcsr( enable ? ( _mm_getcsr() | 0x8000 ) : ( _mm_getcsr() & ~0x8000u ) ); }
	void			FPU_SetDAZ( bool enable ) override { _mm_setcsr( enable ? ( _mm_getcsr() | 0x0040 ) : ( _mm_getcsr() & ~0x0040u ) ); }

	bool			LockMemory( void *, int ) override { return false; }
	bool			UnlockMemory( void *, int ) override { return false; }

	void *			DLL_Load( const char * ) override { return NULL; }
	void *			DLL_GetProcAddress( void *, const char * ) override { return NULL; }
	void			DLL_Unload( void * ) override {}
	void			DLL_GetFileName( const char *, char *, int ) override {}

	sysEvent_t		GenerateMouseButtonEvent( int, bool ) override { return sysEvent_t(); }
	sysEvent_t		GenerateMouseMoveEvent( int, int ) override { return sysEvent_t(); }

	void			OpenURL( const char *, bool ) override {}
	void			StartProcess( const char *, bool ) override {}
};

static idSysTestStub	sysTestStub;
idSys *			sys = &sysTestStub;
