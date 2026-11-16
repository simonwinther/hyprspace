#pragma once

#include "../src/SpaceModel.hpp"
#include "../src/SpaceStore.hpp"

#include <unistd.h>

static void testSpaces() {
    using namespace hyprspace::spaces;
    section("spaces: stable identities, validated names and independent local numbers");
    CSpaceModel model;
    const auto  initial = model.defaultSpace;
    CHECK(model.spaces.size() == 1 && model.active == initial);
    CHECK(validId(initial) && model.space(initial)->name == "Default");
    std::string error;
    CHECK(!model.create(" \t ", &error) && !error.empty());
    CHECK(!model.create("bad\nname"));
    CHECK(!model.create(std::string(257, 'a')));
    CHECK(!model.create(std::string("bad\xc0\xaf")));
    CHECK(model.create("læsehjørne"));
    const auto fun  = model.create(" fun ").value_or("");
    const auto work = model.create("work").value_or("");
    CHECK(validId(fun) && validId(work) && fun != work);
    CHECK(model.spaceNamed("fun") && !model.create("fun"));
    CHECK(model.rename(fun, "hobby") && model.spaceNamed("hobby")->id == fun);
    CHECK(!model.rename(fun, "work") && !model.rename("missing", "name"));
    const auto first = model.addWorkspace(fun, 1, "", false, 101, "native-one", "DP-1").value_or("");
    const auto other = model.addWorkspace(work, 1, "", false, 102, "native-two", "DP-2").value_or("");
    CHECK(validId(first) && validId(other));
    CHECK(model.local(fun, 1) && model.local(work, 1) && model.local(fun, 1)->id != model.local(work, 1)->id);
    CHECK(model.byNative(101) && model.byNative(101)->id == first && !model.byNative(0));
    CHECK(!model.addWorkspace(fun, 1, "duplicate", false));
    CHECK(!model.addWorkspace(fun, 3, "native duplicate", false, 102));
    CHECK(!model.addWorkspace(fun, 3, "name duplicate", false, 103, "native-two"));
    CHECK(!model.addWorkspace(fun, -1, "negative", false));
    CHECK(!model.addWorkspace(fun, 1, "special", true));
    CHECK(model.addWorkspace(fun, 7, "", false));
    CHECK(model.lowestNumber(fun) == 2);
    CHECK(model.select(fun, "DP-1", first));
    CHECK(model.selection(fun, "DP-1") && model.selection(fun, "DP-1")->id == first);
    CHECK(!model.select(work, "DP-1", first));
    CHECK(model.validate(&error));
    const auto stableName = managedWorkspaceName(first);
    CHECK(model.moveWorkspace(first, initial));
    CHECK(model.workspace(first) && model.workspace(first)->space == initial && model.workspace(first)->nativeId == 101);
    CHECK(!model.selection(fun, "DP-1") && managedWorkspaceName(first) == stableName);
    CHECK(model.forgetWorkspace(first) && !model.byNative(101) && !model.forgetWorkspace(first));

    section("spaces: reordering preserves identity, active space, output selections and saved order");
    CSpaceModel ordered;
    const auto  home            = ordered.defaultSpace;
    const auto  school          = ordered.create("School").value();
    const auto  play            = ordered.create("Play").value();
    const auto  study           = ordered.create("Study").value();
    const auto  schoolWorkspace = ordered.addWorkspace(school, 12, "", false, 812, "12", "DP-2").value();
    CHECK(ordered.select(school, "DP-2", schoolWorkspace));
    ordered.active              = school;
    const auto workspaceRecords = ordered.workspaces;
    const auto order            = [&] {
        std::vector<std::string> ids;
        for (const auto& item : ordered.spaces)
            ids.push_back(item.id);
        return ids;
    };
    CHECK(ordered.reorder(study, school, false));
    CHECK(order() == std::vector<std::string>({home, study, school, play}));
    CHECK(ordered.reorder(study, play, true));
    CHECK(order() == std::vector<std::string>({home, school, play, study}));
    CHECK(ordered.reorder(home, study, true));
    CHECK(order() == std::vector<std::string>({school, play, study, home}));
    CHECK(ordered.reorder(home, school, false));
    CHECK(order() == std::vector<std::string>({home, school, play, study}));
    // A filtered picker can move past hidden siblings without reordering them.
    CHECK(ordered.reorder(study, school, false));
    CHECK(order() == std::vector<std::string>({home, study, school, play}));
    CHECK(ordered.active == school && ordered.defaultSpace == home);
    CHECK(ordered.workspaces == workspaceRecords && ordered.selection(school, "DP-2")->id == schoolWorkspace);
    const auto reorderedState = serialize(ordered);
    CHECK(ordered.reorder(school, school, false));
    CHECK(!ordered.reorder("missing", school, true, &error));
    CHECK(!ordered.reorder(school, "missing", false, &error));
    CHECK(serialize(ordered) == reorderedState);
    const auto restoredOrder = deserialize(reorderedState);
    CHECK(restoredOrder && restoredOrder->spaces == ordered.spaces && restoredOrder->workspaces == workspaceRecords && restoredOrder->active == school);

    section("spaces: validated appearance updates are atomic and retain logical ownership");
    CSpaceModel appearance;
    CHECK(appearance.spaces.size() == 1 && appearance.spaces.front().name == "Default");
    CHECK(appearance.spaces.front().icon == DEFAULT_SPACE_ICON && appearance.spaces.front().color == DEFAULT_SPACE_COLOR);
    std::set<std::string_view> iconIds;
    for (const auto& icon : SPACE_ICON_CATALOG) {
        CHECK(iconIds.insert(icon.id).second && !icon.label.empty());
        CHECK(validSpaceIcon(icon.id) && spaceIcon(icon.id)->label == icon.label);
    }
    CHECK(iconIds.size() == 48 && !validSpaceIcon("../unknown.svg"));
    CHECK(normalizeSpaceColor("#AaBBcC") == "#aabbcc");
    for (const auto invalid : {"", "blue", "#abc", "#12345678", "#12x456", "112233", "#112233\n"})
        CHECK(!normalizeSpaceColor(invalid));
    const auto decorated = appearance.create("Study", &error, "graduation-cap", "#AABBCC").value_or("");
    CHECK(validId(decorated) && appearance.space(decorated)->icon == "graduation-cap" && appearance.space(decorated)->color == "#aabbcc");
    const auto decoratedWorkspace = appearance.addWorkspace(decorated, 1, "", false, 501, "appearance-native", "DP-1").value_or("");
    CHECK(appearance.select(decorated, "DP-1", decoratedWorkspace));
    auto beforeAppearance = serialize(appearance);
    CHECK(!appearance.create("Invalid appearance", &error, "unknown", "#112233"));
    CHECK(!appearance.create("Invalid appearance", &error, "heart", "#abcd"));
    CHECK(!appearance.update(decorated, "Must not rename", "unknown", "#112233", &error));
    CHECK(!appearance.update(decorated, "Must not rename", "heart", "#gg1122", &error));
    CHECK(!appearance.update(decorated, "Default", "heart", "#112233", &error));
    CHECK(serialize(appearance) == beforeAppearance);
    CHECK(appearance.update(decorated, std::nullopt, "briefcase", "#F38BA8", &error));
    CHECK(appearance.rename(decorated, "ATDL"));
    CHECK(appearance.space(decorated)->icon == "briefcase" && appearance.space(decorated)->color == "#f38ba8");
    CHECK(appearance.selection(decorated, "DP-1")->id == decoratedWorkspace && appearance.workspace(decoratedWorkspace)->nativeId == 501);
    const auto appearanceRestored = deserialize(serialize(appearance));
    CHECK(appearanceRestored && appearanceRestored->spaces == appearance.spaces && appearanceRestored->workspaces == appearance.workspaces);

    auto legacyAppearance = serialize(appearance);
    for (auto& owner : legacyAppearance["spaces"]) {
        owner.erase("icon");
        owner.erase("color");
    }
    const auto legacyRestored = deserialize(legacyAppearance);
    CHECK(legacyRestored && legacyRestored->workspaces == appearance.workspaces &&
          legacyRestored->space(decorated)->selections == appearance.space(decorated)->selections);
    CHECK(legacyRestored->space(decorated)->icon == DEFAULT_SPACE_ICON && legacyRestored->space(decorated)->color == DEFAULT_SPACE_COLOR);
    legacyAppearance["spaces"][1]["icon"]  = "future-icon";
    legacyAppearance["spaces"][1]["color"] = 17;
    const auto unknownAppearance           = deserialize(legacyAppearance);
    CHECK(unknownAppearance && unknownAppearance->workspaces == appearance.workspaces && unknownAppearance->active == appearance.active);
    CHECK(unknownAppearance->space(decorated)->icon == DEFAULT_SPACE_ICON && unknownAppearance->space(decorated)->color == DEFAULT_SPACE_COLOR);
    legacyAppearance["spaces"][1]["icon"]  = "heart";
    legacyAppearance["spaces"][1]["color"] = "#1122AA";
    const auto normalizedAppearance        = deserialize(legacyAppearance);
    CHECK(normalizedAppearance && normalizedAppearance->space(decorated)->icon == "heart" && normalizedAppearance->space(decorated)->color == "#1122aa");

    section("spaces: deletion preserves sparse numbers before allocating collisions");
    CSpaceModel transfers;
    const auto  destination = transfers.defaultSpace;
    const auto  source      = transfers.create("ATDL").value_or("");
    for (const auto number : {1, 3, 5})
        CHECK(transfers.addWorkspace(destination, number, "", false));
    std::map<int64_t, std::string> moved;
    for (const auto number : {1, 2, 5, 7})
        moved[number] = transfers.addWorkspace(source, number, "", false, 100 + number).value_or("");
    const auto namedSource = transfers.addWorkspace(source, 0, "notes", false).value_or("");
    CHECK(transfers.addWorkspace(destination, 0, "notes", false));
    const auto specialSource = transfers.addWorkspace(source, 0, "scratch", true).value_or("");
    CHECK(!specialSource.empty());
    CHECK(transfers.select(source, "special:DP-1", specialSource));
    CHECK(!transfers.select(source, "DP-1", specialSource));
    CHECK(transfers.addWorkspace(destination, 0, "scratch", true));
    CHECK(transfers.select(source, "DP-3", moved[7]));
    transfers.active = source;
    CHECK(transfers.erase(source, destination, &error));
    CHECK(!transfers.space(source) && transfers.active == destination);
    CHECK(transfers.workspace(moved[1])->number == 4 && transfers.workspace(moved[5])->number == 6);
    CHECK(transfers.workspace(moved[2])->number == 2 && transfers.workspace(moved[7])->number == 7);
    CHECK(transfers.workspace(moved[1])->name == "4" && transfers.workspace(moved[1])->nativeId == 101);
    CHECK(transfers.workspace(namedSource)->name == "notes (2)");
    CHECK(transfers.named(destination, "scratch (2)", true));
    CHECK(transfers.selection(destination, "special:DP-1") && transfers.selection(destination, "special:DP-1")->id == specialSource);
    CHECK(transfers.selection(destination, "DP-3") && transfers.selection(destination, "DP-3")->id == moved[7]);
    CHECK(transfers.validate(&error));
    CHECK(!transfers.erase(destination, destination));
    const auto replacement = transfers.create("replacement").value_or("");
    CHECK(transfers.erase(destination, replacement));
    CHECK(transfers.defaultSpace == replacement && transfers.active == replacement && transfers.validate());

    section("spaces: output hotplug never changes the active space");
    {
        const std::string thesis = "thesis", home = "home";
        // Moving an output's visible workspace makes the compositor refill
        // that output with another, possibly hidden, space's workspace.
        CHECK(nativeActivation(home, thesis, false, true) == ENativeActivation::REFILL);
        // Reconnect restores the output's remembered workspace internally.
        CHECK(nativeActivation(home, thesis, true, false) == ENativeActivation::REFILL);
        CHECK(nativeActivation(home, thesis, true, true) == ENativeActivation::REFILL);
        CHECK(nativeActivation(thesis, thesis, false, true) == ENativeActivation::ACTIVATE);
        CHECK(nativeActivation(thesis, thesis, true, false) == ENativeActivation::ACTIVATE);
        CHECK(nativeActivation("", thesis, false, true) == ENativeActivation::ACTIVATE);
        // Outside hotplug, a request for another space's workspace follows it.
        CHECK(nativeActivation(home, thesis, false, false) == ENativeActivation::SWITCH_SPACE);
        CHECK(nativeActivation(thesis, thesis, false, false) == ENativeActivation::ACTIVATE);
    }

    section("spaces: colliding maximum-length aliases retain valid UTF-8 names");
    for (const std::string glyph : {"a", "æ", "あ", "😀"}) {
        std::string base = "x";
        while (base.size() + glyph.size() <= 256)
            base += glyph;
        base.append(256 - base.size(), 'x');
        CHECK(validName(base) && base.size() == 256);
        for (const auto suffix : {2, 10, 100, 1000}) {
            const auto alias = suffixedWorkspaceName(base, suffix);
            CHECK(validName(alias) && alias.size() <= 256 && alias.ends_with(" (" + std::to_string(suffix) + ")"));
        }
        CSpaceModel aliases;
        const auto  owner    = aliases.defaultSpace;
        const auto  incoming = aliases.create("Incoming").value();
        CHECK(aliases.addWorkspace(owner, 0, base, false));
        CHECK(aliases.addWorkspace(owner, 0, suffixedWorkspaceName(base, 2), false));
        const auto moved = aliases.addWorkspace(incoming, 0, base, false).value();
        CHECK(aliases.moveWorkspace(moved, owner));
        CHECK(aliases.workspace(moved)->name == suffixedWorkspaceName(base, 3) && aliases.validate());
    }

    section("spaces: indexed validation checks large graphs without confusing space and workspace identities");
    CSpaceModel graph;
    graph.spaces.clear();
    for (size_t owner = 0; owner < 64; ++owner) {
        const auto identity = newId();
        graph.spaces.push_back({.id = identity, .name = "Space " + std::to_string(owner), .selections = {}});
        for (int64_t number = 1; number <= 32; ++number) {
            const auto workspace = newId();
            graph.workspaces.push_back({.id = workspace, .space = identity, .number = number, .name = std::to_string(number)});
            graph.spaces.back().selections["Output " + std::to_string(number)] = workspace;
        }
    }
    graph.active = graph.defaultSpace = graph.spaces.front().id;
    CHECK(graph.validate());
    const auto graphState = serialize(graph);
    CHECK(deserialize(graphState));
    auto badGraph                      = graphState;
    badGraph["workspaces"][0]["space"] = graph.workspaces.back().id;
    CHECK(!deserialize(badGraph));
    badGraph                        = graphState;
    badGraph["workspaces"][0]["id"] = graph.spaces.back().id;
    CHECK(!deserialize(badGraph));
    badGraph                                        = graphState;
    badGraph["spaces"][0]["selections"]["Output 1"] = graph.spaces.back().id;
    CHECK(!deserialize(badGraph));
    badGraph                                        = graphState;
    badGraph["spaces"][0]["selections"]["Output 1"] = graph.workspaces.back().id;
    CHECK(!deserialize(badGraph));

    section("spaces: persistence validates complete graphs and rejects unsupported state");
    CHECK(model.update(work, std::nullopt, "palette", "#F9E2AF"));
    model.runtimePins["instance-signature/0x1234"] = true;
    const auto state                               = serialize(model);
    const auto restored                            = deserialize(state, &error);
    CHECK(restored && restored->spaces == model.spaces && restored->workspaces == model.workspaces && restored->active == model.active &&
          restored->runtimePins == model.runtimePins);
    CHECK(!state.contains("history"));
    const auto legacyVisit = newId();
    const nlohmann::json legacyHistory{
        {"version", 1},
        {"cursor", legacyVisit},
        {"entries", {{{"id", legacyVisit},
                      {"space_id", model.active},
                      {"workspace_id", model.workspaces.front().id},
                      {"monitor", "DP-1"},
                      {"window_session", "previous-compositor"},
                      {"window_id", 42},
                      {"window_title", "Editor"},
                      {"time_ms", 12345}}}}};
    for (const auto& discarded : {legacyHistory, nlohmann::json(false), nlohmann::json("invalid"), nlohmann::json(nullptr),
                                 nlohmann::json{{"version", 99}, {"entries", nlohmann::json::array()}}}) {
        auto legacyState       = state;
        legacyState["history"] = discarded;
        const auto loaded      = deserialize(legacyState);
        CHECK(loaded && serialize(*loaded) == state);
    }
    auto broken       = state;
    broken["version"] = 2;
    CHECK(!deserialize(broken, &error));
    broken = state;
    broken.erase("pin_intents");
    CHECK(deserialize(broken) && deserialize(broken)->runtimePins.empty());
    broken["pin_intents"] = {{"instance-signature/0x1234", "invalid"}};
    CHECK(!deserialize(broken));
    broken                           = state;
    broken["workspaces"][0]["space"] = newId();
    CHECK(!deserialize(broken));
    broken = state;
    broken["workspaces"].push_back(broken["workspaces"][0]);
    CHECK(!deserialize(broken));
    broken                            = state;
    broken["workspaces"][0]["number"] = 1.5;
    CHECK(!deserialize(broken));
    broken                                    = state;
    broken["spaces"][0]["selections"]["DP-1"] = newId();
    CHECK(!deserialize(broken));
    broken           = state;
    broken["active"] = newId();
    CHECK(!deserialize(broken));
    CHECK(spaceStatePath("/state", "/home/user") == "/state/hyprspace/spaces.json");
    CHECK(spaceStatePath("relative", "/home/user") == "/home/user/.local/state/hyprspace/spaces.json");
    CHECK(spaceStatePath(nullptr, nullptr).empty());

    section("spaces: atomic backup recovery, immutable async snapshots and failure reporting");
    std::string temporary = (fs::temp_directory_path() / "hyprspace-spaces-XXXXXX").string();
    const auto* directory = mkdtemp(temporary.data());
    CHECK(directory);
    if (!directory)
        return;
    const auto file = fs::path(directory) / "state/spaces.json";
    CHECK(!load(file).model && load(file).error.empty());
    CHECK(save(file, model, &error));
    CHECK(fs::exists(file.string() + ".bak"));
    {
        auto legacyState       = serialize(model);
        legacyState["history"] = legacyHistory;
        std::ofstream(file) << legacyState.dump();
    }
    const auto legacyLoaded = load(file);
    CHECK(legacyLoaded.model && serialize(*legacyLoaded.model) == serialize(model));
    CHECK((fs::status(file).permissions() & fs::perms::group_all) == fs::perms::none);
    CHECK((fs::status(file).permissions() & fs::perms::others_all) == fs::perms::none);
    auto changed = model;
    CHECK(changed.rename(work, "new work"));
    CHECK(save(file, changed, &error));
    CHECK(load(file).model && load(file).model->spaceNamed("new work"));
    {
        std::ofstream(file) << "{ corrupt";
    }
    const auto recovered = load(file);
    CHECK(recovered.model && recovered.recovered && recovered.model->spaceNamed("work"));
    CHECK(save(file, changed));
    {
        std::ofstream(file) << "corrupt again";
    }
    CHECK(load(file).model && load(file).model->spaceNamed("work")); // corrupt primary never replaces good backup
    {
        CSpaceStore store(file);
        store.submit(model);
        CHECK(model.update(work, std::nullopt, "heart", "#112233"));
        CHECK(model.rename(work, "not submitted"));
        CHECK(store.flush() && store.error().empty());
        CHECK(load(file).model && load(file).model->spaceNamed("work"));
        CHECK(load(file).model->space(work)->icon == "palette" && load(file).model->space(work)->color == "#f9e2af");
        for (int i = 0; i < 20; ++i) {
            CHECK(model.rename(work, "work " + std::to_string(i)));
            store.submit(model);
        }
        CHECK(store.flush());
        CHECK(load(file).model && load(file).model->spaceNamed("work 19"));
        CHECK(model.rename(work, "saved on shutdown"));
        store.submit(model);
    }
    CHECK(load(file).model && load(file).model->spaceNamed("saved on shutdown"));
    {
        CSpaceStore bad("relative/spaces.json");
        bad.submit(model);
        CHECK(!bad.flush() && !bad.error().empty());
    }
    {
        std::ofstream(file) << "bad";
        std::ofstream(file.string() + ".bak") << "bad backup";
    }
    CHECK(!load(file).model && !load(file).error.empty());
    CHECK(!save("relative/spaces.json", model));
    fs::remove_all(directory);

    section("spaces: native renames keep unique, valid aliases and backing names");
    {
        CSpaceModel names;
        const auto  owner   = names.defaultSpace;
        const auto  one     = names.addWorkspace(owner, 1, "1", false, 1, "1").value();
        const auto  two     = names.addWorkspace(owner, 2, "2", false, 2, "2").value();
        const auto  dormant = names.addWorkspace(owner, 0, "Mail", false, 0, "Mail").value();
        const auto  scratch = names.addWorkspace(owner, 0, "scratch", true, -98, "special:scratch").value();
        auto&       first   = *names.workspace(one);
        names.adoptNativeAlias(first, "Notes");
        CHECK(first.name == "Notes");
        // `renameworkspace 1` without a name restores the number, never "".
        names.adoptNativeAlias(first, "");
        CHECK(first.name == "1");
        names.adoptNativeAlias(first, " \t");
        CHECK(first.name == "1");
        names.adoptNativeAlias(first, "  Notes  ");
        CHECK(first.name == "Notes");
        // A dormant record's alias stays; the rename becomes a suffixed alias.
        names.adoptNativeAlias(first, "Mail");
        CHECK(first.name == "Mail (2)" && names.workspace(dormant)->name == "Mail");
        // Its backing name moves to the live workspace.
        const auto nobody = [](const SSpaceWorkspace&) { return false; };
        names.claimNativeName(first, "Mail", nobody);
        CHECK(first.nativeName == "Mail" && names.workspace(dormant)->nativeName.empty() && names.validate());
        // A record still shown under the name by a live workspace keeps it.
        names.adoptNativeAlias(*names.workspace(two), "Mail");
        names.claimNativeName(*names.workspace(two), "Mail", [&](const SSpaceWorkspace& other) { return other.id == one; });
        CHECK(names.workspace(two)->name == "Mail (3)" && names.workspace(two)->nativeName.empty() && first.nativeName == "Mail");
        names.claimNativeName(first, "", nobody);
        CHECK(first.nativeName.empty());
        // Special names keep their prefix natively and an empty one changes nothing.
        names.adoptNativeAlias(*names.workspace(scratch), "special:");
        CHECK(names.workspace(scratch)->name == "scratch");
        names.adoptNativeAlias(*names.workspace(scratch), "special:pad");
        CHECK(names.workspace(scratch)->name == "pad");
        // A live workspace's ID displaces a stale claim from a destroyed one.
        names.workspace(dormant)->nativeId = 7;
        names.claimNativeId(first, 7);
        CHECK(first.nativeId == 7 && names.workspace(dormant)->nativeId == 0);
        names.claimNativeId(first, 0);
        CHECK(names.workspace(dormant)->nativeId == 0 && first.nativeId == 0);
        bool saved = true;
        try {
            CHECK(deserialize(serialize(names)));
        } catch (...) {
            saved = false;
        }
        CHECK(saved && names.validate());
        // The previous direct copies produced exactly the states that failed
        // every later save.
        auto broken                 = names;
        broken.workspace(one)->name = "";
        CHECK(!broken.validate());
        broken                            = names;
        broken.workspace(two)->nativeName = "Mail";
        broken.workspace(one)->nativeName = "Mail";
        CHECK(!broken.validate());
    }

    section("spaces: workspace rule selectors name records by number, name or range");
    {
        SSpaceWorkspace numbered{.id = newId(), .space = newId(), .number = 7, .name = "7"};
        SSpaceWorkspace named{.id = newId(), .space = newId(), .number = 0, .name = "Mail"};
        SSpaceWorkspace pad{.id = newId(), .space = newId(), .number = 0, .name = "scratchpad", .special = true};
        CHECK(ruleSelects("7", numbered) && ruleSelects(" 7 ", numbered) && !ruleSelects("8", numbered) && !ruleSelects("07x", numbered));
        CHECK(ruleSelects("r[5-9]", numbered) && ruleSelects("r[7]", numbered) && !ruleSelects("r[8-9]", numbered) && !ruleSelects("r[a-9]", numbered));
        CHECK(ruleSelects("name:Mail", named) && !ruleSelects("name:mail", named) && !ruleSelects("0", named));
        CHECK(ruleSelects("special:scratchpad", pad) && !ruleSelects("scratchpad", pad) && !ruleSelects("special", pad));
        CHECK(!ruleSelects("m[DP-1]", numbered) && !ruleSelects("", numbered) && !ruleSelects("99999999999999999999", numbered));
        CHECK(generatedNumericName("7") && generatedNumericName("3 (2)") && generatedNumericName("12 (10)"));
        CHECK(!generatedNumericName("Mail") && !generatedNumericName("3 (x)") && !generatedNumericName("") && !generatedNumericName("3 (2") &&
              !generatedNumericName(" (2)") && !generatedNumericName("3 ()") && !generatedNumericName("7a"));
    }

    section("spaces: load repair drops duplicate output selections and abandoned numeric records only");
    {
        CSpaceModel damaged;
        damaged.spaces.clear();
        const auto home = newId(), thesis = newId();
        damaged.spaces.push_back({.id = home, .name = "Home", .selections = {}, .icon = "grid", .color = "#89b4fa"});
        damaged.spaces.push_back({.id = thesis, .name = "Thesis", .selections = {}, .icon = "graduation-cap", .color = "#a6e3a1"});
        damaged.defaultSpace     = home;
        damaged.active           = thesis;
        const std::string laptop = "eDP-1", left = "serial:HP Inc.:HP Z27q G3:CN42262KM1", right = "serial:HP Inc.:HP Z27q G3:CN43501JS9",
                          dock = "serial:Microstep:MSI MP273A:PB4HA75503387";
        std::map<std::string, std::string> ids;
        const auto add = [&](const std::string& space, int64_t number, const std::string& name, int64_t nativeId, const std::string& monitor, bool special = false) {
            const auto id      = newId();
            const auto backing = nativeId > 0 ? std::to_string(nativeId) : managedWorkspaceName(id);
            damaged.workspaces.push_back({id, space, number, name, special, nativeId, special ? "special:" + backing : backing, monitor});
            ids[(space == home ? "home:" : "thesis:") + name] = id;
            return id;
        };
        for (int64_t number : {1, 2, 5, 6, 8, 10, 11})
            add(home, number, std::to_string(number), number, laptop);
        add(home, 3, "3", 0, dock);
        add(home, 4, "4", -1350, laptop);
        add(home, 7, "3 (2)", 3, right);
        add(home, 9, "4 (2)", 4, right);
        add(home, 12, "Mail", 0, laptop);
        add(home, 0, "scratchpad", 0, laptop, true);
        for (int64_t number = 1; number <= 6; ++number)
            add(thesis, number, std::to_string(number), -1336 - number, laptop);
        for (int64_t number = 7; number <= 12; ++number)
            add(thesis, number, std::to_string(number), 0, number % 2 ? laptop : left);
        add(thesis, 0, "scratchpad", -98, laptop, true);
        auto& thesisSelections = damaged.space(thesis)->selections;
        thesisSelections       = {{laptop, ids["thesis:3"]}, {left, ids["thesis:3"]}, {right, ids["thesis:1"]}, {dock, ids["thesis:5"]}};
        damaged.workspace(ids["thesis:scratchpad"])->preferredMonitor = "DP-9";
        thesisSelections["special:" + laptop]                         = ids["thesis:scratchpad"];
        thesisSelections["special:" + dock]                           = ids["thesis:scratchpad"];
        damaged.space(home)->selections                     = {{laptop, ids["home:10"]}, {left, ids["home:11"]}, {right, ids["home:4"]}, {dock, ids["home:10"]}};
        damaged.workspace(ids["home:10"])->preferredMonitor = dock;
        CHECK(damaged.validate());
        const auto before = damaged;
        auto       copy   = damaged;
        const auto result = copy.repair([](const SSpaceWorkspace&) { return false; });
        CHECK(copy.validate());
        // Thesis 3 prefers the laptop, which keeps it. Home 10 prefers the dock.
        CHECK(copy.space(thesis)->selections.at(laptop) == ids["thesis:3"] && !copy.space(thesis)->selections.contains(left));
        CHECK(copy.space(home)->selections.at(dock) == ids["home:10"] && !copy.space(home)->selections.contains(laptop));
        // No preference among them: the first output keeps the special workspace.
        CHECK(copy.space(thesis)->selections.at("special:" + laptop) == ids["thesis:scratchpad"] && !copy.space(thesis)->selections.contains("special:" + dock));
        CHECK(result.selections.size() == 3);
        std::set<std::string> removed;
        for (const auto& item : result.workspaces)
            removed.insert(item.id);
        std::set<std::string> expected{ids["home:3 (2)"], ids["home:4 (2)"]};
        for (int number = 7; number <= 12; ++number)
            expected.insert(ids["thesis:" + std::to_string(number)]);
        CHECK(removed == expected);
        // Live-numbered, selected, low, user-named and special records stay.
        for (const auto* kept : {"home:1", "home:2", "home:3", "home:8", "home:Mail", "home:scratchpad", "thesis:2", "thesis:4", "thesis:6", "thesis:scratchpad"})
            CHECK(copy.workspace(ids[kept]) != nullptr);
        for (size_t i = 0; i < before.spaces.size(); ++i)
            CHECK(copy.spaces[i].id == before.spaces[i].id && copy.spaces[i].name == before.spaces[i].name && copy.spaces[i].icon == before.spaces[i].icon &&
                  copy.spaces[i].color == before.spaces[i].color);
        CHECK(copy.active == before.active && copy.defaultSpace == before.defaultSpace);
        CHECK(copy.repair([](const SSpaceWorkspace&) { return false; }).empty());

        // Records a live workspace, window or rule still uses are never removed,
        // and a used record anchors every lower plain number.
        copy                  = damaged;
        const auto inUse      = std::set<std::string>{ids["home:3 (2)"], ids["thesis:9"]};
        const auto usedResult = copy.repair([&](const SSpaceWorkspace& item) { return inUse.contains(item.id); });
        removed.clear();
        for (const auto& item : usedResult.workspaces)
            removed.insert(item.id);
        CHECK((removed == std::set<std::string>{ids["home:4 (2)"], ids["thesis:10"], ids["thesis:11"], ids["thesis:12"]}));
        CHECK(copy.validate());

        // A selected record is in use too.
        copy                                   = damaged;
        copy.space(thesis)->selections["DP-9"] = ids["thesis:12"];
        const auto selectedResult              = copy.repair([](const SSpaceWorkspace&) { return false; });
        CHECK(copy.workspace(ids["thesis:12"]) && copy.workspace(ids["thesis:7"]) && std::ranges::none_of(selectedResult.workspaces, [&](const auto& item) {
                  return item.space == thesis && !item.special && item.number <= 12 && item.number >= 7;
              }));
        CHECK(copy.validate());
    }

    section("spaces: unreadable state is moved aside before any write, never replaced");
    {
        std::string folder = (fs::temp_directory_path() / "hyprspace-quarantine-XXXXXX").string();
        CHECK(mkdtemp(folder.data()));
        const auto state  = fs::path(folder) / "spaces.json";
        const auto backup = fs::path(state.string() + ".bak");
        const auto beside = [&](const std::string& prefix) {
            std::vector<fs::path> found;
            for (const auto& entry : fs::directory_iterator(folder))
                if (entry.path().filename().string().starts_with(prefix))
                    found.push_back(entry.path());
            return found;
        };
        const auto read = [](const fs::path& path) {
            std::ifstream input(path);
            return std::string(std::istreambuf_iterator<char>(input), {});
        };
        // Nothing on disk yet: nothing to move.
        CHECK(quarantine(state) && quarantine(state)->empty());
        {
            std::ofstream(state) << "{ corrupt";
        }
        {
            std::ofstream(backup) << "corrupt backup";
        }
        CHECK(!load(state).model);
        const auto moved = quarantine(state);
        CHECK(moved && moved->size() == 2 && !fs::exists(state) && !fs::exists(backup));
        CHECK(beside("spaces.json.unreadable-").size() == 1 && beside("spaces.json.bak.unreadable-").size() == 1);
        CHECK(read(beside("spaces.json.unreadable-").front()) == "{ corrupt" && read(beside("spaces.json.bak.unreadable-").front()) == "corrupt backup");
        // A fresh model then saves without touching the preserved bytes.
        CSpaceModel fresh;
        CHECK(save(state, fresh) && load(state).model && fs::exists(backup));
        CHECK(beside("spaces.json.unreadable-").size() == 1 && beside("spaces.json.bak.unreadable-").size() == 1);
        // Corruption during a session: the primary is moved aside, the good
        // backup stays, and the next model is written.
        CSpaceModel next;
        CHECK(next.create("Next"));
        {
            std::ofstream(state) << "half written";
        }
        const auto goodBackup = read(backup);
        CHECK(save(state, next) && load(state).model->spaceNamed("Next"));
        CHECK(read(backup) == goodBackup && beside("spaces.json.unreadable-").size() == 2);
        // An unreadable backup is preserved too instead of being overwritten.
        fs::remove(state);
        {
            std::ofstream(backup) << "broken backup";
        }
        CHECK(save(state, next) && load(state).model && deserialize(nlohmann::json::parse(read(backup))));
        CHECK(beside("spaces.json.bak.unreadable-").size() == 2);
        // Two preserved copies in one second never share a name.
        {
            std::ofstream(fs::path(folder) / "twice") << "first";
        }
        const auto firstCopy = preserveUnreadable(fs::path(folder) / "twice");
        {
            std::ofstream(fs::path(folder) / "twice") << "second";
        }
        const auto secondCopy = preserveUnreadable(fs::path(folder) / "twice");
        CHECK(firstCopy && secondCopy && *firstCopy != *secondCopy && read(*firstCopy) == "first" && read(*secondCopy) == "second");
        // A repair snapshot is a decodable copy beside the state.
        const auto snapshot = saveSnapshot(state, "before-repair", next);
        CHECK(snapshot && snapshot->filename().string().starts_with("spaces.json.before-repair-") && deserialize(nlohmann::json::parse(read(*snapshot))));
        // When the state cannot be moved aside it stays where it is: the
        // caller then keeps the session read-only.
        if (geteuid() != 0) {
            {
                std::ofstream(state) << "{ corrupt";
            }
            {
                std::ofstream(backup) << "corrupt backup";
            }
            fs::permissions(folder, fs::perms::owner_read | fs::perms::owner_exec);
            std::string reason;
            CHECK(!quarantine(state, &reason) && !reason.empty());
            fs::permissions(folder, fs::perms::owner_all);
            CHECK(read(state) == "{ corrupt" && read(backup) == "corrupt backup");
        }
        fs::remove_all(folder);
    }
}
