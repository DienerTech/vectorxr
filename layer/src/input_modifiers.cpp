#include "depthxr/input_modifiers.h"

#include <algorithm>
#include <cctype>
#include <string_view>

namespace depthxr {

namespace {

bool EqualsIgnoringCase(std::string_view lhs, std::string_view rhs) {
    return lhs.size() == rhs.size() &&
           std::equal(lhs.begin(), lhs.end(), rhs.begin(), [](char left, char right) {
               return std::tolower(static_cast<unsigned char>(left)) ==
                      std::tolower(static_cast<unsigned char>(right));
           });
}

bool RequiresModifier(const InputBinding& binding, const InputModifier& modifier) {
    return std::any_of(binding.modifiers.begin(), binding.modifiers.end(),
                       [&](const InputModifier& required) { return SameModifierInput(required, modifier); });
}

} // namespace

bool SameModifierInput(const InputModifier& lhs, const InputModifier& rhs) {
    return lhs.input_path == rhs.input_path && EqualsIgnoringCase(lhs.device_guid, rhs.device_guid);
}

bool IsDeclaredModifier(const InputBinding& binding, const std::vector<InputModifier>& declared) {
    if (binding.type != InputBindingType::Device) {
        return false;
    }
    return std::any_of(declared.begin(), declared.end(), [&](const InputModifier& modifier) {
        return modifier.input_path == binding.input_path && EqualsIgnoringCase(modifier.device_guid, binding.device_guid);
    });
}

bool SameModifierSet(const std::vector<InputModifier>& lhs, const std::vector<InputModifier>& rhs) {
    const auto contains_all = [](const std::vector<InputModifier>& set, const std::vector<InputModifier>& of) {
        return std::all_of(of.begin(), of.end(), [&](const InputModifier& modifier) {
            return std::any_of(set.begin(), set.end(),
                               [&](const InputModifier& other) { return SameModifierInput(other, modifier); });
        });
    };
    return contains_all(lhs, rhs) && contains_all(rhs, lhs);
}

InputBinding ModifierBinding(const InputModifier& modifier) {
    InputBinding binding;
    binding.type = InputBindingType::Device;
    binding.device_guid = modifier.device_guid;
    binding.input_path = modifier.input_path;
    binding.product_guid = modifier.product_guid;
    binding.device_name = modifier.device_name;
    binding.input_label = modifier.input_label;
    return binding;
}

bool BindingActsWithModifiers(const InputBinding& binding,
                              bool input_down,
                              const std::vector<InputModifier>& declared,
                              const std::function<bool(const InputModifier&)>& modifier_down) {
    if (!input_down) {
        return false;
    }
    if (binding.modifiers.empty() && declared.empty()) {
        return true;
    }
    if (IsDeclaredModifier(binding, declared)) {
        return false;
    }
    for (const InputModifier& required : binding.modifiers) {
        if (!modifier_down(required)) {
            return false;
        }
    }
    for (const InputModifier& modifier : declared) {
        if (!RequiresModifier(binding, modifier) && modifier_down(modifier)) {
            return false;
        }
    }
    return true;
}

} // namespace depthxr
