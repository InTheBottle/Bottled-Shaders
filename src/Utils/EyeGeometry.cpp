#include "Utils/EyeGeometry.h"

#include <algorithm>
#include <functional>
#include <initializer_list>

namespace Util::EyeGeometry
{
	namespace
	{
		constexpr char FoldPathChar(char a_char)
		{
			if (a_char == '/')
				return '\\';
			return a_char >= 'A' && a_char <= 'Z' ? static_cast<char>(a_char + ('a' - 'A')) : a_char;
		}

		bool ContainsAny(std::string_view a_text, std::initializer_list<std::string_view> a_lowercaseWords)
		{
			return std::ranges::any_of(a_lowercaseWords, [&](std::string_view a_word) {
				return !std::ranges::search(a_text, a_word, std::ranges::equal_to{}, FoldPathChar).empty();
			});
		}
	}

	bool IsEyeTexture(std::string_view a_diffusePath)
	{
		return ContainsAny(a_diffusePath, { "\\eyes\\" });
	}

	bool IsLashTexture(std::string_view a_diffusePath)
	{
		return ContainsAny(a_diffusePath, { "lashes", "eyelash", "brows", "eyebrow", "brow\\" });
	}

	// Lashes and brows count too: like the eyes they must stay as dark as the light that falls on them.
	bool IsEye(RE::BSShaderMaterial::Feature a_feature, bool a_skinned, std::string_view a_name, bool a_eyeTexture, bool a_lashTexture)
	{
		using Feature = RE::BSShaderMaterial::Feature;
		switch (a_feature) {
		case Feature::kEye:
			return true;
		case Feature::kEnvironmentMap:
			// Overlays such as CVEO's EnvironmentScleraLayer only show by their texture folder that they are eyes.
			return ContainsAny(a_name, { "eye" }) || (a_skinned && a_eyeTexture);
		case Feature::kGlowMap:
			return a_skinned && (a_eyeTexture || ContainsAny(a_name, { "eye" }));
		case Feature::kHairTint:
			return a_lashTexture || ContainsAny(a_name, { "lashes", "eyelash", "brows", "eyebrow" });
		case Feature::kDefault:
			return a_skinned && ContainsAny(a_name, { "lashes", "eyelash" });
		default:
			return false;
		}
	}

	bool IsEye(const RE::BSGeometry& a_geometry, const RE::BSLightingShaderMaterialBase& a_material)
	{
		const std::string_view diffuse = a_material.diffuseTexture ? a_material.diffuseTexture->name.c_str() : "";
		return IsEye(a_material.GetFeature(), a_geometry.GetGeometryRuntimeData().skinInstance != nullptr, a_geometry.name.c_str(), IsEyeTexture(diffuse), IsLashTexture(diffuse));
	}
}
