// Binding modifiers (input_modifiers.h): how a binding reads with modifiers
// declared and required, and how configs declare them.

#include "depthxr/config_parser.h"
#include "depthxr/input_modifiers.h"
#include "depthxr/settings_resolver.h"

#include <cctype>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <set>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void Expect(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAILED: " << message << '\n';
        ++g_failures;
    }
}

constexpr const char* kStick = "{11111111-0000-0000-0000-000000000001}";
constexpr const char* kThrottle = "{22222222-0000-0000-0000-000000000002}";

depthxr::InputModifier Modifier(const std::string& guid, const std::string& path) {
    depthxr::InputModifier modifier;
    modifier.device_guid = guid;
    modifier.input_path = path;
    return modifier;
}

depthxr::InputBinding Device(const std::string& guid,
                             const std::string& path,
                             std::vector<depthxr::InputModifier> modifiers = {}) {
    depthxr::InputBinding binding;
    binding.type = depthxr::InputBindingType::Device;
    binding.device_guid = guid;
    binding.input_path = path;
    binding.modifiers = std::move(modifiers);
    return binding;
}

// The physical inputs held, as "guid/path".
struct Held {
    std::set<std::string> inputs;

    bool Down(const std::string& guid, const std::string& path) const { return inputs.count(guid + "/" + path) != 0; }
    bool Down(const depthxr::InputBinding& binding) const { return Down(binding.device_guid, binding.input_path); }
    std::function<bool(const depthxr::InputModifier&)> Reader() const {
        return [this](const depthxr::InputModifier& modifier) { return Down(modifier.device_guid, modifier.input_path); };
    }
};

bool Acts(const depthxr::InputBinding& binding, const std::vector<depthxr::InputModifier>& declared, const Held& held) {
    return depthxr::BindingActsWithModifiers(binding, held.Down(binding), declared, held.Reader());
}

void TestWithoutModifiersABindingReadsAsItsInput() {
    const depthxr::InputBinding b = Device(kStick, "button-2");
    Expect(Acts(b, {}, Held{{std::string(kStick) + "/button-2"}}), "no modifiers: B held acts");
    Expect(!Acts(b, {}, Held{}), "no modifiers: B released does not act");
    // An undeclared button held beside it changes nothing.
    Expect(Acts(b, {}, Held{{std::string(kStick) + "/button-2", std::string(kStick) + "/button-1"}}),
           "no modifiers: another button held does not matter");

    bool reader_called = false;
    depthxr::BindingActsWithModifiers(b, true, {}, [&](const depthxr::InputModifier&) {
        reader_called = true;
        return true;
    });
    Expect(!reader_called, "no modifiers: no modifier is read");
}

void TestARequiredModifierMustBeHeld() {
    const depthxr::InputModifier shift = Modifier(kStick, "button-1");
    const std::vector<depthxr::InputModifier> declared{shift};
    const depthxr::InputBinding shift_b = Device(kStick, "button-2", {shift});
    const std::string b = std::string(kStick) + "/button-2";
    const std::string s = std::string(kStick) + "/button-1";

    Expect(Acts(shift_b, declared, Held{{b, s}}), "Shift+B: Shift and B held acts");
    Expect(!Acts(shift_b, declared, Held{{b}}), "Shift+B: B alone does not act");
    Expect(!Acts(shift_b, declared, Held{{s}}), "Shift+B: Shift alone does not act");
}

void TestADeclaredModifierHeldKeepsOtherBindingsFromActing() {
    const depthxr::InputModifier shift = Modifier(kStick, "button-1");
    const std::vector<depthxr::InputModifier> declared{shift};
    const depthxr::InputBinding plain_b = Device(kStick, "button-2");
    const std::string b = std::string(kStick) + "/button-2";
    const std::string s = std::string(kStick) + "/button-1";

    Expect(Acts(plain_b, declared, Held{{b}}), "exclusivity: B alone acts");
    Expect(!Acts(plain_b, declared, Held{{b, s}}), "exclusivity: Shift held + B, only B bound, does not act");

    // Keyboard bindings follow the same rule.
    depthxr::InputBinding keys;
    keys.type = depthxr::InputBindingType::Keyboard;
    keys.chord = {"Ctrl", "Alt", "F10"};
    Expect(depthxr::BindingActsWithModifiers(keys, true, declared, [](const depthxr::InputModifier&) { return false; }),
           "exclusivity: keys act with no modifier held");
    Expect(!depthxr::BindingActsWithModifiers(keys, true, declared, [](const depthxr::InputModifier&) { return true; }),
           "exclusivity: keys do not act with a modifier held");
}

void TestBAndShiftBShareAButton() {
    const depthxr::InputModifier shift = Modifier(kStick, "button-1");
    const std::vector<depthxr::InputModifier> declared{shift};
    const depthxr::InputBinding plain_b = Device(kStick, "button-2");
    const depthxr::InputBinding shift_b = Device(kStick, "button-2", {shift});
    const std::string b = std::string(kStick) + "/button-2";
    const std::string s = std::string(kStick) + "/button-1";

    Expect(Acts(plain_b, declared, Held{{b}}) && !Acts(shift_b, declared, Held{{b}}), "B held: only B acts");
    Expect(!Acts(plain_b, declared, Held{{b, s}}) && Acts(shift_b, declared, Held{{b, s}}),
           "Shift+B held: only Shift+B acts");
}

void TestSeveralModifiers() {
    const depthxr::InputModifier shift = Modifier(kStick, "button-1");
    const depthxr::InputModifier ctrl = Modifier(kStick, "button-5");
    const std::vector<depthxr::InputModifier> declared{shift, ctrl};
    const depthxr::InputBinding both_b = Device(kStick, "button-2", {ctrl, shift});
    const depthxr::InputBinding shift_b = Device(kStick, "button-2", {shift});
    const std::string b = std::string(kStick) + "/button-2";
    const std::string s = std::string(kStick) + "/button-1";
    const std::string c = std::string(kStick) + "/button-5";

    Expect(Acts(both_b, declared, Held{{b, s, c}}), "Shift+Ctrl+B: all held acts");
    Expect(!Acts(both_b, declared, Held{{b, s}}), "Shift+Ctrl+B: Ctrl missing does not act");
    Expect(!Acts(shift_b, declared, Held{{b, s, c}}), "Shift+B: Ctrl held too does not act");
    Expect(Acts(shift_b, declared, Held{{b, s}}), "Shift+B: Shift held acts");
}

void TestModifierAndButtonOnTwoDevices() {
    // Shift on the throttle, B on the stick.
    const depthxr::InputModifier shift = Modifier(kThrottle, "button-7");
    const std::vector<depthxr::InputModifier> declared{shift};
    const depthxr::InputBinding shift_b = Device(kStick, "button-2", {shift});
    const depthxr::InputBinding plain_b = Device(kStick, "button-2");
    const std::string b = std::string(kStick) + "/button-2";
    const std::string s = std::string(kThrottle) + "/button-7";
    // The same button number on the stick is not the modifier.
    const std::string stick_seven = std::string(kStick) + "/button-7";

    Expect(Acts(shift_b, declared, Held{{b, s}}), "two devices: throttle Shift + stick B acts");
    Expect(!Acts(shift_b, declared, Held{{b, stick_seven}}), "two devices: the stick's button 7 is not Shift");
    Expect(Acts(plain_b, declared, Held{{b, stick_seven}}), "two devices: B with the stick's button 7 acts");
    Expect(!Acts(plain_b, declared, Held{{b, s}}), "two devices: B with throttle Shift held does not act");
}

void TestADeclaredModifierHasNoActionOfItsOwn() {
    const depthxr::InputModifier shift = Modifier(kStick, "button-1");
    const std::vector<depthxr::InputModifier> declared{shift};
    const std::string s = std::string(kStick) + "/button-1";
    // Device GUIDs compare without regard to case.
    std::string upper = kStick;
    for (char& character : upper) {
        character = static_cast<char>(std::toupper(static_cast<unsigned char>(character)));
    }
    const depthxr::InputBinding on_shift = Device(upper, "button-1");
    Expect(depthxr::IsDeclaredModifier(on_shift, declared), "a binding on the modifier's button is recognized");
    Expect(!depthxr::BindingActsWithModifiers(on_shift, true, declared, [](const depthxr::InputModifier&) { return true; }),
           "a binding on a declared modifier never acts");
}

void TestSameModifierSetIgnoresOrder() {
    const depthxr::InputModifier shift = Modifier(kStick, "button-1");
    const depthxr::InputModifier ctrl = Modifier(kThrottle, "button-5");
    Expect(depthxr::SameModifierSet({shift, ctrl}, {ctrl, shift}), "modifier sets compare in any order");
    Expect(!depthxr::SameModifierSet({shift}, {shift, ctrl}), "modifier sets differ by a modifier");
    Expect(depthxr::SameModifierSet({}, {}), "empty modifier sets are the same");
}

std::string Config(const std::string& core_extra, const std::string& turbo_bindings) {
    return R"({"version":3,"core":{"enabled":true,"logLevel":"info")" + core_extra +
           R"(},"applications":[],"modules":{"depthxr":{"enabled":false,"defaults":{"stereoBoost":1,"convergence":0},)"
           R"("bindings":{"toggleEnabled":{"type":"none"}},"profiles":[]},"pivotxr":{"enabled":false,"defaults":{},"profiles":[]},)"
           R"("turbo":{"enabled":true,"toggleBindings":)" + turbo_bindings + "}}}";
}

void TestConfigWithoutModifiersIsUnchanged() {
    const depthxr::ParseResult parsed = depthxr::ParseConfig(Config("",
        std::string(R"([{"type":"device","deviceGuid":")") + kStick + R"(","inputPath":"button-2"},{"type":"keyboard","chord":["Ctrl","F10"]}])"));
    Expect(parsed.ok, "config without modifiers parses: " + parsed.error);
    Expect(parsed.document.core.modifiers.empty(), "config without modifiers declares none");
    for (const depthxr::InputBinding& binding : parsed.document.turbo.toggle_bindings) {
        Expect(binding.modifiers.empty(), "config without modifiers: bindings require none");
    }
}

void TestConfigDeclaresAndRequiresModifiers() {
    const std::string modifiers = std::string(R"(,"modifiers":[{"deviceGuid":")") + kThrottle +
        R"(","inputPath":"button-7","deviceName":"Throttle","inputLabel":"Button 7"},)"
        R"({"deviceGuid":")" + kStick + R"(","inputPath":"hat-1-up"}])";
    const std::string bindings = std::string(R"([{"type":"device","deviceGuid":")") + kStick +
        R"(","inputPath":"button-2","modifiers":[{"deviceGuid":")" + kThrottle + R"(","inputPath":"button-7"}]},)"
        R"({"type":"keyboard","chord":["F8"],"modifiers":[{"deviceGuid":")" + kStick + R"(","inputPath":"hat-1-up"}]}])";
    const depthxr::ParseResult parsed = depthxr::ParseConfig(Config(modifiers, bindings));
    Expect(parsed.ok, "config with modifiers parses: " + parsed.error);
    if (!parsed.ok) {
        return;
    }
    const auto& declared = parsed.document.core.modifiers;
    Expect(declared.size() == 2 && declared[0].device_guid == kThrottle && declared[0].input_path == "button-7" &&
               declared[0].device_name == "Throttle" && declared[0].input_label == "Button 7" &&
               declared[1].input_path == "hat-1-up",
           "core.modifiers parsed");
    const auto& toggles = parsed.document.turbo.toggle_bindings;
    Expect(toggles.size() == 2 && toggles[0].modifiers.size() == 1 && toggles[0].modifiers[0].device_guid == kThrottle &&
               toggles[1].modifiers.size() == 1 && toggles[1].modifiers[0].input_path == "hat-1-up",
           "binding modifiers parsed");

    // They reach the resolved settings the layer reads.
    const depthxr::ResolvedRuntimeConfig resolved = depthxr::ResolveRuntimeConfig(parsed.document, "DCS.exe");
    Expect(resolved.core.modifiers.size() == 2 && resolved.turbo.toggle_bindings.size() == 2 &&
               resolved.turbo.toggle_bindings[0].modifiers.size() == 1,
           "modifiers resolved");
}

void TestDuplicateModifiersCountOnce() {
    const std::string modifiers = std::string(R"(,"modifiers":[{"deviceGuid":")") + kStick +
        R"(","inputPath":"button-1"},{"deviceGuid":")" + kStick + R"(","inputPath":"button-1"}])";
    const depthxr::ParseResult parsed = depthxr::ParseConfig(Config(modifiers, "[]"));
    Expect(parsed.ok && parsed.document.core.modifiers.size() == 1, "a modifier listed twice is one: " + parsed.error);
}

void TestMalformedModifiersAreRejected() {
    const depthxr::ParseResult not_array = depthxr::ParseConfig(Config(R"(,"modifiers":{})", "[]"));
    Expect(!not_array.ok, "core.modifiers must be an array");
    const depthxr::ParseResult no_guid = depthxr::ParseConfig(Config(R"(,"modifiers":[{"inputPath":"button-1"}])", "[]"));
    Expect(!no_guid.ok, "a modifier needs a deviceGuid");
    const depthxr::ParseResult bad_binding = depthxr::ParseConfig(Config("",
        R"([{"type":"keyboard","chord":["F8"],"modifiers":[{"deviceGuid":"x"}]}])"));
    Expect(!bad_binding.ok, "a binding's modifier needs an inputPath");
}

} // namespace

void TestTheModifiersAreReadAtThePress() {
    const depthxr::InputModifier shift = Modifier(kThrottle, "button-7");
    const std::vector<depthxr::InputModifier> declared{shift};
    const depthxr::InputBinding plain = Device(kStick, "button-2");
    const depthxr::InputBinding shifted = Device(kStick, "button-2", {shift});
    const std::string b = std::string(kStick) + "/button-2";
    const std::string s = std::string(kThrottle) + "/button-7";
    depthxr::ModifierLatch latch;
    const auto poll = [&](const depthxr::InputBinding& binding, const Held& held) {
        return latch.Acts(binding, held.Down(binding), declared, held.Reader());
    };

    // Shift, then B, then Shift released before B: Shift+B holds, B never acts.
    Expect(!poll(plain, Held{{s}}) && !poll(shifted, Held{{s}}), "latch: Shift alone acts for neither");
    Expect(!poll(plain, Held{{s, b}}) && poll(shifted, Held{{s, b}}), "latch: Shift+B pressed acts as Shift+B");
    Expect(!poll(plain, Held{{b}}), "latch: Shift released under B does not make B act");
    Expect(poll(shifted, Held{{b}}), "latch: Shift+B keeps acting until B is released");
    Expect(!poll(plain, Held{}) && !poll(shifted, Held{}), "latch: B released ends the press");

    // B, then Shift tapped under it: B holds, Shift+B never acts.
    Expect(poll(plain, Held{{b}}) && !poll(shifted, Held{{b}}), "latch: B pressed alone acts as B");
    Expect(poll(plain, Held{{b, s}}) && !poll(shifted, Held{{b, s}}), "latch: Shift pressed under B changes nothing");
    Expect(poll(plain, Held{{b}}) && !poll(shifted, Held{{b}}), "latch: Shift released under B changes nothing");
    Expect(!poll(plain, Held{}) && !poll(shifted, Held{}), "latch: B released");

    // The next press reads the modifiers afresh.
    Expect(!poll(plain, Held{{s, b}}) && poll(shifted, Held{{s, b}}), "latch: a new press reads Shift again");
}

void TestALatchReadAfterAGapIsANewPress() {
    using Clock = depthxr::ModifierLatch::Clock;
    const depthxr::InputModifier shift = Modifier(kThrottle, "button-7");
    const std::vector<depthxr::InputModifier> declared{shift};
    const depthxr::InputBinding plain = Device(kStick, "button-2");
    const Held with_shift{{std::string(kStick) + "/button-2", std::string(kThrottle) + "/button-7"}};
    const Held alone{{std::string(kStick) + "/button-2"}};
    depthxr::ModifierLatch latch;
    const Clock::time_point start{};

    Expect(!latch.Acts(plain, true, declared, with_shift.Reader(), start), "gap: Shift+B pressed, B does not act");
    // Read on time, the press holds although Shift was released.
    Expect(!latch.Acts(plain, true, declared, alone.Reader(), start + std::chrono::milliseconds(30)),
           "gap: polled on time, the press holds");
    // Not read for a while (the release went unseen): a new press.
    Expect(latch.Acts(plain, true, declared, alone.Reader(), start + std::chrono::seconds(2)),
           "gap: read after a gap, B is pressed afresh");
}

int main() {
    TestWithoutModifiersABindingReadsAsItsInput();
    TestARequiredModifierMustBeHeld();
    TestADeclaredModifierHeldKeepsOtherBindingsFromActing();
    TestBAndShiftBShareAButton();
    TestSeveralModifiers();
    TestModifierAndButtonOnTwoDevices();
    TestADeclaredModifierHasNoActionOfItsOwn();
    TestSameModifierSetIgnoresOrder();
    TestConfigWithoutModifiersIsUnchanged();
    TestConfigDeclaresAndRequiresModifiers();
    TestDuplicateModifiersCountOnce();
    TestMalformedModifiersAreRejected();
    TestTheModifiersAreReadAtThePress();
    TestALatchReadAfterAGapIsANewPress();
    if (g_failures != 0) {
        std::cerr << g_failures << " input modifier test(s) failed\n";
        return 1;
    }
    std::cout << "input modifier tests passed\n";
    return 0;
}
