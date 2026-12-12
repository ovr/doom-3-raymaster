Doom 3 BFG Edition GPL Source Code
==================================

This file contains the following sections:

GENERAL NOTES
LICENSE

GENERAL NOTES
=============

Game data and patching:
-----------------------

This source release does not contain any game data, the game data is still
covered by the original EULA and must be obeyed as usual.

You must patch the game to the latest version.

Note that Doom 3 BFG Edition is available from the Steam store at
http://store.steampowered.com/app/208200/


Compiling on Windows:
---------------------

The build uses CMake (3.30 or newer) and Microsoft Visual Studio 2022
(the free Build Tools are enough) with the Windows 10 (or newer) SDK.
Only 64-bit (x64) builds are supported. The legacy DirectX SDK is not
needed: audio uses XAudio2 2.9, so the game requires Windows 10 or newer.

Configure and build from the repository root:

	cmake --preset vs2022-x64
	cmake --build --preset release      (or: debug, retail)

The executable is placed in build\vs2022-x64\bin\<Configuration>\Doom3BFG.exe.
build\vs2022-x64\Doom3BFG.sln can be opened in Visual Studio.

For Ninja, run from an "x64 Native Tools Command Prompt for VS 2022":

	cmake --preset ninja-x64
	cmake --build --preset ninja-release

Options: -DD3BFG_WARNINGS_AS_ERRORS=ON enables /WX for the engine code.
-DD3BFG_NRD=OFF builds without NVIDIA NRD, the denoiser of the ray traced
passes (on when third_party/NRD is checked out; see EXCLUDED CODE below);
without it the traced shadows, indirect light and reflections are unfiltered.

AMD FSR comes from AMD's FidelityFX SDK v2.4.0, a shallow submodule in
third_party/FidelityFX-SDK: its FFX API headers and AMD's signed DLLs. The
build copies amd_fidelityfx_loader_dx12.dll and amd_fidelityfx_upscaler_dx12.dll
next to the exe: copy them into the game install with it. They need the
Visual C++ 2015-2022 runtime. Without them FSR is not offered.
-DD3BFG_FSR=OFF builds without FSR (on when the submodule is checked out; see
EXCLUDED CODE below).


The editor:
-----------

Doom3Editor.exe is a level and material editor built with the game: a 3D
viewport, entities and lights, a content browser, a material editor and
Play in Editor. Its interface needs Qt 6, which is not in the repository:

	powershell -ExecutionPolicy Bypass -File tools/qt/install-qt.ps1
	cmake --preset vs2022-x64

Without Qt only "Doom3Editor.exe --bare" (the viewport alone) is built.
Copy Doom3Editor.exe and the "editor" folder next to it into the game
install. Maps and materials are saved into the save path, never into the
game install; the game needs "+set fs_resourceLoadPriority 0" to load them.


Steam:
------
The Doom 3 BFG Edition GPL Source Code release does not include functionality for integrating with 
Steam.  This includes roaming profiles, achievements, leaderboards, matchmaking, the overlay, or
any other Steam features.


Bink:
-----

The Doom 3 BFG Edition GPL Source Code release does not include functionality for rendering Bink Videos.


Back End Rendering of Stencil Shadows:
--------------------------------------

The Doom 3 BFG Edition GPL Source Code release does not include functionality enabling rendering
of stencil shadows via the "depth fail" method, a functionality commonly known as "Carmack's Reverse".


Other platforms, updated source code, security issues:
------------------------------------------------------

If you have obtained this source code several weeks after the time of release,
it is likely that you can find modified and improved versions of the engine in
various open source projects across the internet.

Depending what is your interest with the source code, those may be a better starting point.


LICENSE
=======

See COPYING.txt for the GNU GENERAL PUBLIC LICENSE

ADDITIONAL TERMS:  The Doom 3 BFG Edition GPL Source Code is also subject to certain additional terms. You should have received a copy of these additional terms immediately following the terms and conditions of the GNU GPL which accompanied the Doom 3 BFG Edition GPL Source Code.  If not, please request a copy in writing from id Software at id Software LLC, c/o ZeniMax Media Inc., Suite 120, Rockville, Maryland 20850 USA.

EXCLUDED CODE:  The code described below and contained in the Doom 3 BFG Edition GPL Source Code release is not part of the Program covered by the GPL and is expressly excluded from its terms.  You are solely responsible for obtaining from the copyright holder a license for such code and complying with the applicable license terms.

JPEG library
-----------------------------------------------------------------------------
neo/renderer/jpeg-6/*

Copyright (C) 1991-1995, Thomas G. Lane

Permission is hereby granted to use, copy, modify, and distribute this
software (or portions thereof) for any purpose, without fee, subject to these
conditions:
(1) If any part of the source code for this software is distributed, then this
README file must be included, with this copyright and no-warranty notice
unaltered; and any additions, deletions, or changes to the original files
must be clearly indicated in accompanying documentation.
(2) If only executable code is distributed, then the accompanying
documentation must state that "this software is based in part on the work of
the Independent JPEG Group".
(3) Permission for use of this software is granted only if the user accepts
full responsibility for any undesirable consequences; the authors accept
NO LIABILITY for damages of any kind.

These conditions apply to any software derived from or based on the IJG code,
not just to the unmodified library.  If you use our work, you ought to
acknowledge us.

NOTE: unfortunately the README that came with our copy of the library has
been lost, so the one from release 6b is included instead. There are a few
'glue type' modifications to the library to make it easier to use from
the engine, but otherwise the dependency can be easily cleaned up to a
better release of the library.

Qt (the editor only)
---------------------------------------------------------------------------
Not in this repository and not linked into the game.

The level and material editor (editor/, Doom3Editor.exe) loads its interface
from editor/Doom3EditorUI.dll, which uses Qt 6 (Core, Gui, Widgets) under the
GNU Lesser General Public License version 3. Qt is linked dynamically: the Qt
DLLs next to Doom3EditorUI.dll can be replaced by other builds of the same Qt
version. tools/qt/install-qt.ps1 downloads the kit the build uses; the Qt
sources and the LGPL text are at https://www.qt.io/download-open-source and
https://www.gnu.org/licenses/lgpl-3.0.html. When you pass the editor on, pass
this notice and the LGPLv3 text with it.

Qt is Copyright (C) The Qt Company Ltd. and other contributors.

zlib library
---------------------------------------------------------------------------
third_party/zlib/* (git submodule, zlib 1.4)

Copyright (C) 1995-2026 Jean-loup Gailly and Mark Adler

This software is provided 'as-is', without any express or implied
warranty.  In no event will the authors be held liable for any damages
arising from the use of this software.

Permission is granted to anyone to use this software for any purpose,
including commercial applications, and to alter it and redistribute it
freely, subject to the following restrictions:

1. The origin of this software must not be misrepresented; you must not
 claim that you wrote the original software. If you use this software
 in a product, an acknowledgment in the product documentation would be
 appreciated but is not required.
2. Altered source versions must be plainly marked as such, and must not be
 misrepresented as being the original software.
3. This notice may not be removed or altered from any source distribution.

bc7enc_rdo
---------------------------------------------------------------------------
third_party/bc7enc_rdo/* (git submodule, commit b943862)

The BC7, BC5 and BC4 encoders and decoders of the texture baking. Only
bc7enc.cpp, bc7decomp.cpp and rgbcx.cpp are compiled. They are Copyright (c)
2020-2021 Richard Geldreich, Jr. under the MIT license or, at your choice, in
the public domain (Unlicense); see third_party/bc7enc_rdo/LICENSE. The repo's
bc7e.ispc (Apache 2.0) and lodepng (its own license) are not used.

NVIDIA Real-Time Denoisers (NRD), optional
---------------------------------------------------------------------------
third_party/NRD/* (git submodule, NRD 4.18.0)
third_party/MathLib/* and third_party/ShaderMake/* (git submodules, MIT)

NRD is Copyright (c) NVIDIA CORPORATION and is under the NVIDIA RTX SDKs
License (third_party/NRD/LICENSE.txt), which is not compatible with the GNU
GPL: it allows NRD only as object code inside an application, passed on under
terms at least as protective as NVIDIA's own. A Doom3BFG.exe built with NRD
(the default when the submodule is checked out) can therefore not be
distributed as GPL software. Configure with -DD3BFG_NRD=OFF for a build
without it. base/shaders/include/nrd/ holds copies of NRD's NRD.hlsli and
NRDConfig.hlsli, made by the configure. MathLib and ShaderMake (the shader
build tool) are Copyright (c) NVIDIA CORPORATION under the MIT license
(their LICENSE.txt).

AMD FidelityFX SDK (FSR), optional
---------------------------------------------------------------------------
third_party/FidelityFX-SDK/* (a submodule, FidelityFX SDK v2.4.0)

The FidelityFX SDK is Copyright (C) Advanced Micro Devices, Inc.
(third_party/FidelityFX-SDK/Kits/FidelityFX/docs/license.md). The FFX API
headers the engine compiles with (Kits/FidelityFX/api/include/*,
upscalers/include/ffx_upscale.h) are under the MIT license. AMD's signed
amd_fidelityfx_loader_dx12.dll and amd_fidelityfx_upscaler_dx12.dll are under
AMD's own license, not the GNU GPL: they may be redistributed in binary form
only, with AMD's copyright notice, permission notice and disclaimers, and
must not be reverse engineered, decompiled or disassembled. The exe never
links them; it loads them at run time from its own folder when they are
there, and offers no FSR without them. A build with -DD3BFG_FSR=OFF has none
of AMD's code.

ACES 2.0 output transform
---------------------------------------------------------------------------
neo/renderer/Aces2.cpp
neo/renderer/Aces2.h
base/shaders/include/aces2.hlsli

A port of the ACES2 code of OpenColorIO 2.6, itself a port of the CTL of the
ACES Project (Copyright Contributors to the ACES Project, Apache-2.0).

Copyright Contributors to the OpenColorIO Project.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are
met:

* Redistributions of source code must retain the above copyright
  notice, this list of conditions and the following disclaimer.
* Redistributions in binary form must reproduce the above copyright
  notice, this list of conditions and the following disclaimer in the
  documentation and/or other materials provided with the distribution.
* Neither the name of the copyright holder nor the names of its
  contributors may be used to endorse or promote products derived from
  this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
"AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

Base64 implementation
---------------------------------------------------------------------------
neo/idlib/Base64.cpp

Copyright (c) 1996 Lars Wirzenius.  All rights reserved.

June 14 2003: TTimo <ttimo@idsoftware.com>
	modified + endian bug fixes
	http://bugs.debian.org/cgi-bin/bugreport.cgi?bug=197039

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:

1. Redistributions of source code must retain the above copyright
   notice, this list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright
   notice, this list of conditions and the following disclaimer in the
   documentation and/or other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT,
INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,
STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.

IO for uncompress .zip files using zlib
---------------------------------------------------------------------------
neo/framework/Unzip.cpp
neo/framework/Unzip.h

Copyright (C) 1998 Gilles Vollant
zlib is Copyright (C) 1995-1998 Jean-loup Gailly and Mark Adler

  This software is provided 'as-is', without any express or implied
  warranty.  In no event will the authors be held liable for any damages
  arising from the use of this software.

  Permission is granted to anyone to use this software for any purpose,
  including commercial applications, and to alter it and redistribute it
  freely, subject to the following restrictions:

  1. The origin of this software must not be misrepresented; you must not
     claim that you wrote the original software. If you use this software
     in a product, an acknowledgment in the product documentation would be
     appreciated but is not required.
  2. Altered source versions must be plainly marked as such, and must not be
     misrepresented as being the original software.
  3. This notice may not be removed or altered from any source distribution.

MD4 Message-Digest Algorithm
-----------------------------------------------------------------------------
neo/idlib/hashing/MD4.cpp
Copyright (C) 1991-2, RSA Data Security, Inc. Created 1991. All
rights reserved.

License to copy and use this software is granted provided that it
is identified as the "RSA Data Security, Inc. MD4 Message-Digest
Algorithm" in all material mentioning or referencing this software
or this function.

License is also granted to make and use derivative works provided
that such works are identified as "derived from the RSA Data
Security, Inc. MD4 Message-Digest Algorithm" in all material
mentioning or referencing the derived work.

RSA Data Security, Inc. makes no representations concerning either
the merchantability of this software or the suitability of this
software for any particular purpose. It is provided "as is"
without express or implied warranty of any kind.

These notices must be retained in any copies of any part of this
documentation and/or software.

MD5 Message-Digest Algorithm
-----------------------------------------------------------------------------
neo/idlib/hashing/MD5.cpp
This code implements the MD5 message-digest algorithm.
The algorithm is due to Ron Rivest.  This code was
written by Colin Plumb in 1993, no copyright is claimed.
This code is in the public domain; do with it what you wish.

CRC32 Checksum
-----------------------------------------------------------------------------
neo/idlib/hashing/CRC32.cpp
Copyright (C) 1995-1998 Mark Adler

Timidity
---------------------------------------------------------------------------
doomclassic/timidity/*

Copyright (c) 1995 Tuukka Toivonen 

From http://www.cgs.fi/~tt/discontinued.html :

If you'd like to continue hacking on TiMidity, feel free. I'm
hereby extending the TiMidity license agreement: you can now 
select the most convenient license for your needs from (1) the
GNU GPL, (2) the GNU LGPL, or (3) the Perl Artistic License.  
