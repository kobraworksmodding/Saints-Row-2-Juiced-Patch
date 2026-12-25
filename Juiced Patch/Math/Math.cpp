// Math.cpp (Clippy95)
// --------------------
// Created: 1/15/2025

#include "../FileLogger.h"
#include "../Patcher/patch.h"
#include "../GameConfig.h"
#include "Math.h"
#include <cstdint>
#include "../Player/Input.h"
#include "../UtilsGlobal.h"
namespace Math
{
	void matrix_multiply_safe(matrix* result, const matrix* lhs, const matrix* rhs) {
		auto safe_dot = [](float a1, float a2, float a3) -> float {
			return (std::isnan(a1) || std::isnan(a2) || std::isnan(a3)) ? 0.0f : a1 + a2 + a3;
			};

		auto safe_mul = [](float a, float b) -> float {
			return (std::isnan(a) || std::isnan(b)) ? 0.0f : a * b;
			};

		result->rvec.x = safe_dot(safe_mul(lhs->rvec.x, rhs->rvec.x),
			safe_mul(lhs->rvec.y, rhs->uvec.x),
			safe_mul(lhs->rvec.z, rhs->fvec.x));

		result->rvec.y = safe_dot(safe_mul(lhs->rvec.x, rhs->rvec.y),
			safe_mul(lhs->rvec.y, rhs->uvec.y),
			safe_mul(lhs->rvec.z, rhs->fvec.y));

		result->rvec.z = safe_dot(safe_mul(lhs->rvec.x, rhs->rvec.z),
			safe_mul(lhs->rvec.y, rhs->uvec.z),
			safe_mul(lhs->rvec.z, rhs->fvec.z));

		result->uvec.x = safe_dot(safe_mul(lhs->uvec.x, rhs->rvec.x),
			safe_mul(lhs->uvec.y, rhs->uvec.x),
			safe_mul(lhs->uvec.z, rhs->fvec.x));

		result->uvec.y = safe_dot(safe_mul(lhs->uvec.x, rhs->rvec.y),
			safe_mul(lhs->uvec.y, rhs->uvec.y),
			safe_mul(lhs->uvec.z, rhs->fvec.y));

		result->uvec.z = safe_dot(safe_mul(lhs->uvec.x, rhs->rvec.z),
			safe_mul(lhs->uvec.y, rhs->uvec.z),
			safe_mul(lhs->uvec.z, rhs->fvec.z));

		result->fvec.x = safe_dot(safe_mul(lhs->fvec.x, rhs->rvec.x),
			safe_mul(lhs->fvec.y, rhs->uvec.x),
			safe_mul(lhs->fvec.z, rhs->fvec.x));

		result->fvec.y = safe_dot(safe_mul(lhs->fvec.x, rhs->rvec.y),
			safe_mul(lhs->fvec.y, rhs->uvec.y),
			safe_mul(lhs->fvec.z, rhs->fvec.y));

		result->fvec.z = safe_dot(safe_mul(lhs->fvec.x, rhs->rvec.z),
			safe_mul(lhs->fvec.y, rhs->uvec.z),
			safe_mul(lhs->fvec.z, rhs->fvec.z));
	}

	// Only reached when a NaN shows up. Goes through a temporary so result may alias an operand.
	static __declspec(noinline) void matrix_multiply_nan(matrix* result, const matrix* lhs, const matrix* rhs) {
		matrix fixed;
		matrix_multiply_safe(&fixed, lhs, rhs);
		*result = fixed;
	}

	// Same result as matrix_multiply_safe, bit for bit. A NaN in any operand or product always reaches
	// the sum, so one check on the finished rows replaces the 80+ isnan checks of the scalar version.
	void __cdecl matrix_multiply(matrix* result, const matrix* lhs, const matrix* rhs) {
		static_assert(sizeof(matrix) == 36);
		const float* l = &lhs->rvec.x;
		const float* r = &rhs->rvec.x;
		const __m128 r0 = _mm_loadu_ps(r);
		const __m128 r1 = _mm_loadu_ps(r + 3);
		// fvec is the last 12 bytes, load it from one float earlier to stay inside the matrix.
		const __m128 r2 = _mm_castsi128_ps(_mm_srli_si128(_mm_castps_si128(_mm_loadu_ps(r + 5)), 4));

		auto row = [&](const float* v) {
			return _mm_add_ps(_mm_add_ps(
				_mm_mul_ps(_mm_set1_ps(v[0]), r0),
				_mm_mul_ps(_mm_set1_ps(v[1]), r1)),
				_mm_mul_ps(_mm_set1_ps(v[2]), r2));
			};
		const __m128 o0 = row(l), o1 = row(l + 3), o2 = row(l + 6);

		const __m128 nan = _mm_or_ps(_mm_cmpunord_ps(o0, o1), _mm_cmpunord_ps(o2, o2));
		if (_mm_movemask_ps(nan) & 7) {
			matrix_multiply_nan(result, lhs, rhs);
			return;
		}
		float* o = &result->rvec.x;
		_mm_storeu_ps(o, o0);
		_mm_storeu_ps(o + 3, o1);
		_mm_storel_pi(reinterpret_cast<__m64*>(o + 6), o2);
		_mm_store_ss(o + 8, _mm_movehl_ps(o2, o2));
	}

	namespace Fixes {
		SafetyHookInline matrix_operator_multiplication_midhook{};

		// eax = result, edx = lhs, ecx = rhs. Runs for every matrix product in the game, so it keeps the
		// registers itself instead of paying for a full mid hook context (popfd + mispredicted ret).
		static void __declspec(naked) matrix_multiply_stub() {
			static const DWORD resume = 0x00BE313F;
			__asm {
				push eax
				push ecx
				push edx
				sub esp, 128
				movups [esp], xmm0
				movups [esp + 16], xmm1
				movups [esp + 32], xmm2
				movups [esp + 48], xmm3
				movups [esp + 64], xmm4
				movups [esp + 80], xmm5
				movups [esp + 96], xmm6
				movups [esp + 112], xmm7
				push ecx
				push edx
				push eax
				call matrix_multiply
				add esp, 12
				movups xmm0, [esp]
				movups xmm1, [esp + 16]
				movups xmm2, [esp + 32]
				movups xmm3, [esp + 48]
				movups xmm4, [esp + 64]
				movups xmm5, [esp + 80]
				movups xmm6, [esp + 96]
				movups xmm7, [esp + 112]
				add esp, 128
				pop edx
				pop ecx
				pop eax
				jmp resume
			}
		}
		SafetyHookInline sub_9EE620{};
		signed char SSE_hack = 1;
		DWORD* _stdcall sub_9EE620_sse4(DWORD* a1, float a2, float a3, float a4, float a5)
		{
			__m128 v5;
			__m128 v6;
			__m128 v7;
			__m128i v8;
			__m128i v9;
			__m128i v10;
			DWORD* result;
			unsigned int v12;

			v5 = _mm_set_ps(a5, a4, a3, a2);


			v6 = _mm_set1_ps(1.0f);
			v5 = _mm_add_ps(v5, v6);

			v7 = _mm_set1_ps(127.5f);
			v5 = _mm_mul_ps(v5, v7);


			v8 = _mm_cvtps_epi32(v5);


			v9 = _mm_packus_epi32(v8, v8);


			v10 = _mm_packus_epi16(v9, v9);


			v12 = _mm_extract_epi32(v10, 0);

			result = a1;
			*a1 = v12;

			return result;
		}
		DWORD* _stdcall sub_9EE620_sse2(DWORD* a1, float a2, float a3, float a4, float a5)
		{
			__m128 v5;
			__m128 v6;
			__m128 v7;
			__m128i v8;
			DWORD* result;

			v5 = _mm_set_ps(a5, a4, a3, a2);

			v6 = _mm_set1_ps(1.0f);
			v5 = _mm_add_ps(v5, v6);


			v7 = _mm_set1_ps(127.5f);
			v5 = _mm_mul_ps(v5, v7);

			v8 = _mm_cvtps_epi32(v5);

			// Saturate like the SSE4 version does, masking with 0xFF wrapped 1.01 around to 0.
			v8 = _mm_packs_epi32(v8, v8);
			v8 = _mm_packus_epi16(v8, v8);

			result = a1;

			*a1 = static_cast<DWORD>(_mm_cvtsi128_si32(v8));

			return result;
		}
		DWORD* _stdcall sub_9EE620_dbg(DWORD* a1, float a2, float a3, float a4, float a5) {
			switch (SSE_hack) {
			case 0:
				return sub_9EE620.stdcall<DWORD*>(a1, a2, a3, a4, a5);
				break;
			case 1:
				return sub_9EE620_sse2(a1, a2, a3, a4, a5);
				break;
			case 2:
				return sub_9EE620_sse4(a1, a2, a3, a4, a5);
				break;
			default:
				return sub_9EE620_sse2(a1, a2, a3, a4, a5);
				break;
			}
		}

		SafetyHookInline sub_BDB4F0_hook{};
		static void* sub_BDB4F0_original;
		alignas(16) static const float unpack_scale[4] = { 2.0f / 255.0f, 2.0f / 255.0f, 2.0f / 255.0f, 2.0f / 255.0f };
		alignas(16) static const float unpack_one[4] = { 1.0f, 1.0f, 1.0f, 1.0f };

		// Unpacks 4 bytes to [-1, 1]. eax = bytes, ecx = xyz out, [esp + 8] = pointer to w. Needs SSE4.1.
		// edx is free, the original uses it as scratch. (w used to be written over the pointer itself.)
		// The whole job is a dozen instructions, a mid hook around it cost several times that.
		static void __declspec(naked) sub_BDB4F0_stub() {
			static const DWORD resume = 0x00BDB54E;
			__asm {
				cmp SSE_hack, 0
				je original
				sub esp, 32
				movups [esp], xmm0
				movups [esp + 16], xmm1
				movd xmm0, dword ptr [eax]
				pmovzxbd xmm0, xmm0
				cvtdq2ps xmm0, xmm0
				mulps xmm0, xmmword ptr unpack_scale
				subps xmm0, xmmword ptr unpack_one
				movlps qword ptr [ecx], xmm0
				movhlps xmm1, xmm0
				movss dword ptr [ecx + 8], xmm1
				shufps xmm1, xmm1, 0x55
				mov edx, dword ptr [esp + 40]
				movss dword ptr [edx], xmm1
				movups xmm0, [esp]
				movups xmm1, [esp + 16]
				add esp, 32
				jmp resume
			original:
				jmp sub_BDB4F0_original
			}
		}
		signed char FixWater = 1;
		bool SimulateWaterBug = false;
		uint32_t _ftol2_sse_jmp_hook()
		{
			double value;
			__asm {
				fstp[value]
			}
			return (uint32_t)std::lround(value);
		}

		void Init() {
			// human_cash::operator+ adds two signed 32-bit cent balances, then
			// sign-extends the already wrapped sum before applying its limits.
			// $20m + $20m therefore becomes negative and adjust_cash clears it.
			// Widen both operands before addition and saturate to the native range.
			static auto cashAddition = safetyhook::create_mid(0x00549D40, [](SafetyHookContext& ctx) {
				const int64_t sum = static_cast<int64_t>(static_cast<int32_t>(ctx.eax))
					+ static_cast<int32_t>(ctx.edx);
				const auto cash = static_cast<int32_t>((std::clamp)(sum,
					int64_t{-2000000000}, int64_t{2000000000}));
				*reinterpret_cast<int32_t*>(ctx.ecx) = cash;
				ctx.eax = ctx.ecx;
				ctx.edx = cash < 0 ? 0xFFFFFFFFu : 0u;
				ctx.eip = 0x00549D74; // Existing return; no stack arguments are popped here.
			});
			// this is garage_get_repair_cost, returns 49 99 and so on PC, but console does 50, 100 
			patchJmp((void*)0xAB81B4, _ftol2_sse_jmp_hook);
			int cpuinfo[4]{};
			__cpuid(cpuinfo, 1);
			bool sse1 = cpuinfo[3] & (1 << 25) || false;
			bool sse2 = cpuinfo[3] & (1 << 26) || false;
			bool sse3 = cpuinfo[2] & (1 << 0) || false;
			bool ssse3 = cpuinfo[2] & (1 << 9) || false;
			bool sse4_1 = cpuinfo[2] & (1 << 19) || false;
			bool sse4_2 = cpuinfo[2] & (1 << 20) || false;

	bool allowMathFix = (sse2 || sse4_1) && GameConfig::GetValue("Debug", "FastMath", 1, "Replaces old in-game math functions with more optimized SSE2+ functions, provides a major FPS boost in certain areas of the game\nAlso helps achieve better performance parity between AMD and Intel CPUs, as AMD CPUs previously had worse performance with the original functions compared to Intel CPUs. (Clippy95 & Tervel)");
	bool allowMathFixdbg = (sse2 || sse4_1) && (GameConfig::GetValue("Debug", "FastMath", 1, "Replaces old in-game math functions with more optimized SSE2+ functions, provides a major FPS boost in certain areas of the game\nAlso helps achieve better performance parity between AMD and Intel CPUs, as AMD CPUs previously had worse performance with the original functions compared to Intel CPUs. (Clippy95 & Tervel)") == 255);
			// Idea to fix issue #14 IK/Foot issue getting messed up, the actual call cause is at 0x0x00CE9600, but rn im doing this globally as it makes the most sense - Clippy95
			matrix_operator_multiplication_midhook = safetyhook::create_inline(0x00BE2F57, &matrix_multiply_stub);
			if (!allowMathFix)
				return;
			SSE_hack = 1;
			//if (allowMathFix) {
			//	if (sse2 && !sse4_1) {
			//		sub_9EE620 = safetyhook::create_inline(0x9EE620, &sub_9EE620_sse2);
			//		Logger::TypedLog("MATH", "Patching several math functions for better performance: SSE{}\n", 2);
			//		//patchJmp((void*)0x9EE620, &sub_9EE620_sse2);
			//	}
			//	else if (sse4_1) {
			//		sub_9EE620 = safetyhook::create_inline(0x9EE620, &sub_9EE620_sse4);
			//	//patchJmp((void*)0x9EE620, &sub_9EE620_sse4);
			//	Logger::TypedLog("MATH", "Patching several math functions for better performance: SSE{}\n", 4);
			//		SSE_hack = 2;
			//	}
			//}
			//else {
			
			// Okay for some reason the dbg switch case function is faster than letting it route to the SSE2/SSE4 functions?? -- Clippy95
				sub_9EE620 = safetyhook::create_inline(0x9EE620, &sub_9EE620_dbg);
				if (sse4_1)
					SSE_hack = 2;
				else if (sse2)
					SSE_hack = 1;
				Logger::TypedLog("MATH", "Patching several math functions for better performance: SSE{}\n", sse4_1 ? 4 : 2);
			if (sse4_1) {
				// Enabled only once the trampoline address is known, the stub needs it.
				sub_BDB4F0_hook = safetyhook::create_inline(0x00BDB4F1, &sub_BDB4F0_stub, safetyhook::InlineHook::StartDisabled);
				if (sub_BDB4F0_hook) {
					sub_BDB4F0_original = sub_BDB4F0_hook.original<void*>();
					(void)sub_BDB4F0_hook.enable();
				}
			}

			static vector2 smoothed_cam_dir = vector2::zero();
			static bool smooth_init = false;
			static constexpr float SMOOTH_RATE = 0.08f;
			static float bug_timer = 0.0f;

			// This is a work around and not a proper fix. -- Clippy
	if(GameConfig::GetValue("Debug","FixWaterVolumeCameraBug",1, "Implements a workaround to water volume causing tsunami like waves when flicking camera orientation around for a few seconds (only was possible with mouse) (Clippy95)"))
			static auto watervol_midhook1 = safetyhook::create_mid(0x72635C, [](SafetyHookContext& ctx) {
				vector2* cam_forward = (vector2*)(ctx.esp + 0x14);

				/*if (SimulateWaterBug) {
					float game_frametime = *(float*)0xE8437C;
					game_frametime = (std::min)(game_frametime, 0.1f);

					bug_timer += game_frametime * 15.0f;  // Higher frequency for rapid changes
					float crazy_x = std::sin(bug_timer * 25.0f) * 1.5f;  // Realistic magnitude ~1.5
					float crazy_y = std::cos(bug_timer * 20.0f) * 1.3f;  // Different frequency, ~1.3 max

					// Apply realistic orientation changes
					*cam_forward = vector2(crazy_x, crazy_y);
				}
				*/


					if (Input::g_lastInput != Input::GAME_LAST_INPUT::MOUSE) {
						return;
					}

					if (!smooth_init) {
						smoothed_cam_dir = *cam_forward;
						smooth_init = true;
						return;
					}

					vector2 delta = *cam_forward - smoothed_cam_dir;
					float delta_magnitude = delta.magnitude();
					bool is_rapid_change = delta_magnitude > 1.0f;

					//if (is_rapid_change)
					//	printf("rapid change detected: %.2f\n", delta_magnitude);

					if (!cam_forward->isNull()) {
						float adaptive_rate = is_rapid_change ? 0.005f : SMOOTH_RATE; 


						smoothed_cam_dir = smoothed_cam_dir.lerp(*cam_forward, adaptive_rate);
						*cam_forward = smoothed_cam_dir;
					}
					else {
						// If current vector is null, gradually decay the smoothed vector
						smoothed_cam_dir = smoothed_cam_dir * (1.0f - SMOOTH_RATE);
						// If smoothed vector becomes very small, zero it out
						if (smoothed_cam_dir.magnitude() < 1e-6f) {
							smoothed_cam_dir = vector2::zero();
						}
					}
					return;
				
				});

		}
	}
	void Init() {
		Math::Fixes::Init();
	}
}

void matrix::multiply(const matrix* lhs, const matrix* rhs)
{
	Math::matrix_multiply(this,lhs,rhs);
}
