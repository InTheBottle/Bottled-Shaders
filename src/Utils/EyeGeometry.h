#pragma once

#include <string_view>

/// Which shapes count as eyes (State::ExtraShaderDescriptors::IsEye): eyeballs, their overlays, lashes and brows.
namespace Util::EyeGeometry
{
	/** @brief Whether a diffuse path lies in an eye texture folder. */
	bool IsEyeTexture(std::string_view a_diffusePath);

	/** @brief Whether a diffuse path names lashes or brows. */
	bool IsLashTexture(std::string_view a_diffusePath);

	/** @brief Whether a Lighting shape is an eye. The texture flags are IsEyeTexture and IsLashTexture of its diffuse. */
	bool IsEye(RE::BSShaderMaterial::Feature a_feature, bool a_skinned, std::string_view a_name, bool a_eyeTexture, bool a_lashTexture);

	/** @brief IsEye for a live geometry and its material. */
	bool IsEye(const RE::BSGeometry& a_geometry, const RE::BSLightingShaderMaterialBase& a_material);
}
