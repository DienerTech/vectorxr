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

std::string LowerCase(std::string_view text) {
    std::string lower(text);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
    return lower;
}

std::string ModifierKey(const InputModifier& modifier) {
    return LowerCase(modifier.device_guid) + '/' + modifier.input_path;
}

// One key per binding as the latch tells them apart: its input and the set
// of modifiers it requires (in any order, GUIDs in any case).
std::string LatchKey(const InputBinding& binding) {
    std::string key;
    if (binding.type == InputBindingType::Device) {
        key = "device:" + LowerCase(binding.device_guid) + '/' + binding.input_path;
    } else {
        key = "keyboard:";
        for (const std::string& key_name : binding.chord) {
            key += LowerCase(key_name) + '+';
        }
    }
    std::vector<std::string> modifiers;
    modifiers.reserve(binding.modifiers.size());
    for (const InputModifier& modifier : binding.modifiers) {
        modifiers.push_back(ModifierKey(modifier));
    }
    std::sort(modifiers.begin(), modifiers.end());
    modifiers.erase(std::unique(modifiers.begin(), modifiers.end()), modifiers.end());
    for (const std::string& modifier : modifiers) {
        key += '|' + modifier;
    }
    return key;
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

bool ModifierLatch::Acts(const InputBinding& binding,
                         bool input_down,
                         const std::vector<InputModifier>& declared,
                         const std::function<bool(const InputModifier&)>& modifier_down,
                         Clock::time_point now) {
    std::string key = LatchKey(binding);
    if (!input_down) {
        pressed_.erase(key);
        return false;
    }
    const auto found = pressed_.find(key);
    if (found != pressed_.end() && now - found->second.last_read <= kStalePress) {
        found->second.last_read = now;
        return found->second.acts;
    }
    // Bindings no longer read (a feature turned off with its button held)
    // would otherwise stay here for good.
    if (pressed_.size() >= 64) {
        std::erase_if(pressed_, [&](const auto& entry) { return now - entry.second.last_read > kStalePress; });
    }
    const bool acts = BindingActsWithModifiers(binding, true, declared, modifier_down);
    pressed_.insert_or_assign(std::move(key), Press{acts, now});
    return acts;
}

} // namespace depthxr
