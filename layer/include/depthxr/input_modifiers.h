#pragma once

#include "depthxr/settings.h"

#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace depthxr {

// Binding modifiers, as in DCS: the user declares device buttons as modifiers
// (core.modifiers), and a binding can require some of them held. Two bindings
// can then share a button: B acts alone, Shift+B with Shift held.
//
// The rules, applied wherever a binding is read (OpenXrLayer::PollInputBindingDown):
// - a binding acts only if each modifier it requires is held as its input is
//   pressed (ModifierLatch keeps that answer until the input is released);
// - a declared modifier held that the binding does not require keeps the
//   binding from acting (Shift held + B, with only "B" bound: nothing acts);
// - a declared modifier has no action of its own: a binding on it never acts.
// With no modifier declared and none required, a binding reads exactly as its
// own input does.

// The same physical input: device instance GUIDs compare without regard to
// case (DirectInput's text form varies), input paths exactly.
bool SameModifierInput(const InputModifier& lhs, const InputModifier& rhs);
// The binding's own input is a declared modifier (a device binding only).
bool IsDeclaredModifier(const InputBinding& binding, const std::vector<InputModifier>& declared);
// The binding requires the same modifiers, in any order.
bool SameModifierSet(const std::vector<InputModifier>& lhs, const std::vector<InputModifier>& rhs);
// A device binding that reads the modifier's input.
InputBinding ModifierBinding(const InputModifier& modifier);

// Whether a binding whose own input reads `input_down` acts, given the
// declared modifiers and a reader for whether a modifier is held. The reader
// is called only when the answer depends on it.
bool BindingActsWithModifiers(const InputBinding& binding,
                              bool input_down,
                              const std::vector<InputModifier>& declared,
                              const std::function<bool(const InputModifier&)>& modifier_down);

// Whether a binding acts, decided once when its input is pressed and kept
// until it is released, as DCS reads a modifier with the press. Read on the
// current state instead, a binding would act again whenever a modifier
// changes under a held button: Shift released before B, Shift+B hands over
// to B and B fires too.
class ModifierLatch {
public:
    bool Acts(const InputBinding& binding,
              bool input_down,
              const std::vector<InputModifier>& declared,
              const std::function<bool(const InputModifier&)>& modifier_down);

private:
    // By binding (its input and the modifiers it requires): whether it acts
    // for the press under way. Released inputs have no entry.
    std::unordered_map<std::string, bool> pressed_;
};

} // namespace depthxr
