/**************************************************************************/
/*  test_lsp.h                                                            */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#pragma once

#ifdef TOOLS_ENABLED

#ifndef GDSCRIPT_NO_LSP

#include "../gdscript_analyzer.h"
#include "../gdscript_linter.h"
#include "../language_server/gdscript_analysis_service.h"
#include "../language_server/gdscript_extend_parser.h"
#include "../language_server/gdscript_language_protocol.h"
#include "../language_server/gdscript_workspace.h"
#include "../language_server/godot_lsp.h"
#include "gdscript_test_runner.h"
#include "test_gdscript_language_transport.h"

#include "core/io/dir_access.h"
#include "core/io/resource_loader.h"
#include "core/string/regex.h"
#include "editor/file_system/editor_file_system.h"
#include "scene/main/node.h"
#include "tests/test_macros.h"

#include <thirdparty/doctest/doctest.h>

class TestGDScriptLanguageProtocolInitializer {
public:
	static int setup_client() {
		GDScriptLanguageProtocol *proto = GDScriptLanguageProtocol::get_singleton();
		Ref<GDScriptLanguageProtocol::LSPeer> peer = memnew(GDScriptLanguageProtocol::LSPeer);
		peer->analysis_session = proto->analysis_service->create_session();
		peer->analysis_session_id = peer->analysis_session->get_session_id();
		const int client_id = proto->next_client_id++;
		proto->clients.insert(client_id, peer);
		proto->active_client_id = client_id;
		return client_id;
	}

	static Ref<GDScriptAnalysisSession> get_session(int p_client_id) {
		GDScriptLanguageProtocol *proto = GDScriptLanguageProtocol::get_singleton();
		const Ref<GDScriptLanguageProtocol::LSPeer> *peer = proto->clients.getptr(p_client_id);
		return peer ? (*peer)->analysis_session : Ref<GDScriptAnalysisSession>();
	}

	static void allow_markdown_tag(int p_client_id, const String &p_tag) {
		GDScriptLanguageProtocol::get_singleton()->clients.get(p_client_id)->behavior.markdown_allowed_html_tags.insert(p_tag);
	}

	static int get_active_client_id() {
		return GDScriptLanguageProtocol::get_singleton()->active_client_id;
	}

	static bool remove_client(int p_client_id) {
		return GDScriptLanguageProtocol::get_singleton()->_remove_client(p_client_id);
	}

	static void open_transport() {
		TestGDScriptLanguageTransport::open(GDScriptLanguageProtocol::get_singleton()->transport);
	}

	static bool queue_transport_event(const GDScriptLanguageTransport::Event &p_event) {
		return TestGDScriptLanguageTransport::push_event(GDScriptLanguageProtocol::get_singleton()->transport, p_event);
	}

	static int get_pending_transport_event_count() {
		return GDScriptLanguageProtocol::get_singleton()->transport.get_pending_event_count();
	}

	static int get_pending_transport_response_count() {
		return GDScriptLanguageProtocol::get_singleton()->transport.get_pending_response_count();
	}

	static bool pop_transport_response(int &r_client_id, String &r_message) {
		return TestGDScriptLanguageTransport::pop_response(GDScriptLanguageProtocol::get_singleton()->transport, r_client_id, r_message);
	}

	static int get_client_count() {
		return GDScriptLanguageProtocol::get_singleton()->clients.size();
	}

	static bool is_transport_accepting() {
		return GDScriptLanguageProtocol::get_singleton()->transport.is_accepting();
	}
};

template <>
struct doctest::StringMaker<LSP::Position> {
	static doctest::String convert(const LSP::Position &p_val) {
		return p_val.to_string().utf8().get_data();
	}
};

template <>
struct doctest::StringMaker<LSP::Range> {
	static doctest::String convert(const LSP::Range &p_val) {
		return p_val.to_string().utf8().get_data();
	}
};

template <>
struct doctest::StringMaker<GodotPosition> {
	static doctest::String convert(const GodotPosition &p_val) {
		return p_val.to_string().utf8().get_data();
	}
};

namespace GDScriptTests {

// LSP GDScript test scripts are located inside project of other GDScript tests:
// Cannot reset `ProjectSettings` (singleton) -> Cannot load another workspace and resources in there.
// -> Reuse GDScript test project. LSP specific scripts are then placed inside `lsp` folder.
//    Access via `res://lsp/my_script.gd`.
const String root = "modules/gdscript/tests/scripts/";

/*
 * After use:
 * * `memdelete` returned `GDScriptLanguageProtocol`.
 * * Call `GDScriptTests::::finish_language`.
 */
GDScriptLanguageProtocol *initialize(const String &p_root) {
	Error err = OK;
	Ref<DirAccess> dir(DirAccess::open(p_root, &err));
	REQUIRE_MESSAGE(err == OK, "Could not open specified root directory");
	String absolute_root = dir->get_current_dir();
	init_language(absolute_root);

	// Recreate the singleton for each test, to ensure a clean state.
	memdelete(GDScriptLanguageProtocol::get_singleton());
	CHECK(GDScriptLanguageProtocol::get_singleton() == nullptr);
	GDScriptLanguageProtocol *proto = memnew(GDScriptLanguageProtocol);
	TestGDScriptLanguageProtocolInitializer::setup_client();

	return proto;
}

#ifdef THREADS_ENABLED
struct NetworkPollContext {
	GDScriptLanguageProtocol *protocol = nullptr;
	SafeFlag finished;
};

static void poll_network_from_worker(void *p_userdata) {
	NetworkPollContext *context = static_cast<NetworkPollContext *>(p_userdata);
	context->protocol->poll_network(1000);
	context->finished.set();
}
#endif // THREADS_ENABLED

LSP::Position pos(const int p_line, const int p_character) {
	LSP::Position p;
	p.line = p_line;
	p.character = p_character;
	return p;
}

LSP::Range range(const LSP::Position p_start, const LSP::Position p_end) {
	LSP::Range r;
	r.start = p_start;
	r.end = p_end;
	return r;
}

LSP::TextDocumentPositionParams pos_in(const LSP::DocumentUri &p_uri, const LSP::Position p_pos) {
	LSP::TextDocumentPositionParams params;
	params.textDocument.uri = p_uri;
	params.position = p_pos;
	return params;
}

const LSP::DocumentSymbol *test_resolve_symbol_at(const String &p_uri, const LSP::Position p_pos, const String &p_expected_uri, const String &p_expected_name, const LSP::Range &p_expected_range) {
	Ref<GDScriptWorkspace> workspace = GDScriptLanguageProtocol::get_singleton()->get_workspace();

	LSP::TextDocumentPositionParams params = pos_in(p_uri, p_pos);
	const LSP::DocumentSymbol *symbol = workspace->resolve_symbol(params);
	CHECK(symbol);

	if (symbol) {
		CHECK_EQ(symbol->uri, p_expected_uri);
		CHECK_EQ(symbol->name, p_expected_name);
		CHECK_EQ(symbol->selectionRange, p_expected_range);
	}

	return symbol;
}

struct InlineTestData {
	LSP::Range range;
	String text;
	String name;
	String ref;

	static bool try_parse(const Vector<String> &p_lines, const int p_line_number, InlineTestData &r_data) {
		String line = p_lines[p_line_number];

		RegEx regex = RegEx("^\\t*#[ |]*(?<range>(?<left><)?\\^+)(\\s+(?<name>(?!->)\\S+))?(\\s+->\\s+(?<ref>\\S+))?");
		Ref<RegExMatch> match = regex.search(line);
		if (match.is_null()) {
			return false;
		}

		// Find first line without leading comment above current line.
		int target_line = p_line_number;
		while (target_line >= 0) {
			String dedented = p_lines[target_line].lstrip("\t");
			if (!dedented.begins_with("#")) {
				break;
			}
			target_line--;
		}
		if (target_line < 0) {
			return false;
		}
		r_data.range.start.line = r_data.range.end.line = target_line;

		String marker = match->get_string("range");
		int i = line.find(marker);
		REQUIRE(i >= 0);
		r_data.range.start.character = i;
		if (!match->get_string("left").is_empty()) {
			// Include `#` (comment char) in range.
			r_data.range.start.character--;
		}
		r_data.range.end.character = i + marker.length();

		String target = p_lines[target_line];
		r_data.text = target.substr(r_data.range.start.character, r_data.range.end.character - r_data.range.start.character);

		r_data.name = match->get_string("name");
		r_data.ref = match->get_string("ref");

		return true;
	}
};

Vector<InlineTestData> read_tests(const String &p_path) {
	Error err;
	String source = FileAccess::get_file_as_string(p_path, &err);
	REQUIRE_MESSAGE(err == OK, vformat("Cannot read '%s'", p_path));

	// Format:
	// ```gdscript
	// var foo = bar + baz
	// #   | |   | |   ^^^ name -> ref
	// #   | |   ^^^ -> ref
	// #   ^^^ name
	//
	// func my_func():
	// #    ^^^^^^^ name
	//     var value = foo + 42
	//     #   ^^^^^ name
	//     print(value)
	//     #     ^^^^^ -> ref
	// ```
	//
	// * `^`: Range marker.
	// * `name`: Unique name. Can contain any characters except whitespace chars.
	// * `ref`: Reference to unique name.
	//
	// Notes:
	// * If range should include first content-char (which is occupied by `#`): use `<` for next marker.
	//   -> Range expands 1 to left (-> includes `#`).
	//   * Note: Means: Range cannot be single char directly marked by `#`, but must be at least two chars (marked with `#<`).
	// * Comment must start at same ident as line its marked (-> because of tab alignment...).
	// * Use spaces to align after `#`! -> for correct alignment
	// * Between `#` and `^` can be spaces or `|` (to better visualize what's marked below).
	PackedStringArray lines = source.split("\n");

	PackedStringArray names;
	Vector<InlineTestData> data;
	for (int i = 0; i < lines.size(); i++) {
		InlineTestData d;
		if (InlineTestData::try_parse(lines, i, d)) {
			if (!d.name.is_empty()) {
				// Safety check: names must be unique.
				if (names.has(d.name)) {
					FAIL(vformat("Duplicated name '%s' in '%s'. Names must be unique!", d.name, p_path));
				}
				names.append(d.name);
			}

			data.append(d);
		}
	}

	return data;
}

void test_resolve_symbol(const String &p_uri, const InlineTestData &p_test_data, const Vector<InlineTestData> &p_all_data) {
	if (p_test_data.ref.is_empty()) {
		return;
	}

	SUBCASE(vformat("Can resolve symbol '%s' at %s to '%s'", p_test_data.text, p_test_data.range.to_string(), p_test_data.ref).utf8().get_data()) {
		const InlineTestData *target = nullptr;
		for (int i = 0; i < p_all_data.size(); i++) {
			if (p_all_data[i].name == p_test_data.ref) {
				target = &p_all_data[i];
				break;
			}
		}
		REQUIRE_MESSAGE(target, vformat("No target for ref '%s'", p_test_data.ref));

		Ref<GDScriptWorkspace> workspace = GDScriptLanguageProtocol::get_singleton()->get_workspace();
		LSP::Position pos = p_test_data.range.start;

		SUBCASE("start of identifier") {
			pos.character = p_test_data.range.start.character;
			test_resolve_symbol_at(p_uri, pos, p_uri, target->text, target->range);
		}

		SUBCASE("inside identifier") {
			pos.character = (p_test_data.range.end.character + p_test_data.range.start.character) / 2;
			test_resolve_symbol_at(p_uri, pos, p_uri, target->text, target->range);
		}

		SUBCASE("end of identifier") {
			pos.character = p_test_data.range.end.character;
			test_resolve_symbol_at(p_uri, pos, p_uri, target->text, target->range);
		}
	}
}

Vector<InlineTestData> filter_ref_towards(const Vector<InlineTestData> &p_data, const String &p_name) {
	Vector<InlineTestData> res;

	for (const InlineTestData &d : p_data) {
		if (d.ref == p_name) {
			res.append(d);
		}
	}

	return res;
}

void test_resolve_symbols(const String &p_uri, const Vector<InlineTestData> &p_test_data, const Vector<InlineTestData> &p_all_data) {
	for (const InlineTestData &d : p_test_data) {
		test_resolve_symbol(p_uri, d, p_all_data);
	}
}

void assert_no_errors_in(const String &p_path) {
	Error err;
	String source = FileAccess::get_file_as_string(p_path, &err);
	REQUIRE_MESSAGE(err == OK, vformat("Cannot read '%s'", p_path));

	GDScriptParser parser;
	err = parser.parse(source, p_path, true);
	REQUIRE_MESSAGE(err == OK, vformat("Errors while parsing '%s'", p_path));

	GDScriptAnalyzer analyzer(&parser);
	err = analyzer.analyze();

#ifdef DEBUG_ENABLED
	if (err == OK) {
		GDScriptLinter linter(parser);
		err = linter.lint();
	}
#endif

	REQUIRE_MESSAGE(err == OK, vformat("Errors while analyzing '%s'", p_path));
}

// Note:
// * Cursor is BETWEEN chars
//	 * `va|r` -> cursor between `a`&`r`
//   * `var`
//        ^
//      -> Character on `r` -> cursor between `a`&`r`s for tests:
// * Line & Char:
//   * LSP: both 0-based
//   * Godot: both 1-based
TEST_SUITE("[Modules][GDScript][LSP][Editor]") {
	TEST_CASE("Network polling only transfers messages; semantic processing stays on the main thread") {
		GDScriptLanguageProtocol *proto = initialize(root);
		REQUIRE(proto);
		TestGDScriptLanguageProtocolInitializer::open_transport();
		const int client_id = TestGDScriptLanguageProtocolInitializer::get_active_client_id();
		const String request = R"({"jsonrpc":"2.0","id":1,"method":"test/missing","params":{}})";
		REQUIRE(TestGDScriptLanguageProtocolInitializer::queue_transport_event(GDScriptLanguageTransport::Event(GDScriptLanguageTransport::EVENT_MESSAGE, client_id, request)));

#ifdef THREADS_ENABLED
		NetworkPollContext context;
		context.protocol = proto;
		Thread worker;
		worker.start(poll_network_from_worker, &context);
		worker.wait_to_finish();
		CHECK(context.finished.is_set());
#else
		proto->poll_network(1000);
#endif // THREADS_ENABLED

		CHECK_EQ(TestGDScriptLanguageProtocolInitializer::get_pending_transport_event_count(), 1);
		CHECK_EQ(TestGDScriptLanguageProtocolInitializer::get_pending_transport_response_count(), 0);
		proto->poll_main_thread(100000);
		CHECK_EQ(TestGDScriptLanguageProtocolInitializer::get_active_client_id(), LSP_NO_CLIENT);
		CHECK_EQ(TestGDScriptLanguageProtocolInitializer::get_pending_transport_event_count(), 0);
		CHECK_EQ(TestGDScriptLanguageProtocolInitializer::get_pending_transport_response_count(), 1);

		int response_client_id = LSP_NO_CLIENT;
		String response;
		REQUIRE(TestGDScriptLanguageProtocolInitializer::pop_transport_response(response_client_id, response));
		CHECK_EQ(response_client_id, client_id);
		CHECK(response.contains("Content-Length:"));
		CHECK(response.contains(itos(JSONRPC::METHOD_NOT_FOUND)));

		proto->stop();
		memdelete(proto);
		CHECK(GDScriptLanguageProtocol::get_singleton() == nullptr);
		finish_language();
	}

	TEST_CASE("Transport connection and shutdown events own analysis session lifecycle") {
		GDScriptLanguageProtocol *proto = initialize(root);
		REQUIRE(proto);
		TestGDScriptLanguageProtocolInitializer::open_transport();
		Ref<GDScriptAnalysisService> service = proto->get_analysis_service();
		const int original_client_id = TestGDScriptLanguageProtocolInitializer::get_active_client_id();
		Ref<GDScriptAnalysisSession> original_session = TestGDScriptLanguageProtocolInitializer::get_session(original_client_id);
		REQUIRE(original_session.is_valid());
		const uint64_t original_session_id = original_session->get_session_id();

		const int connected_client_id = 42;
		REQUIRE(TestGDScriptLanguageProtocolInitializer::queue_transport_event(GDScriptLanguageTransport::Event(GDScriptLanguageTransport::EVENT_CONNECTED, connected_client_id)));
		proto->poll_main_thread(100000);
		Ref<GDScriptAnalysisSession> connected_session = TestGDScriptLanguageProtocolInitializer::get_session(connected_client_id);
		REQUIRE(connected_session.is_valid());
		const uint64_t connected_session_id = connected_session->get_session_id();
		CHECK(service->get_session(connected_session_id).is_valid());

		REQUIRE(TestGDScriptLanguageProtocolInitializer::queue_transport_event(GDScriptLanguageTransport::Event(GDScriptLanguageTransport::EVENT_DISCONNECTED, connected_client_id)));
		proto->poll_main_thread(100000);
		CHECK(service->get_session(connected_session_id).is_null());
		CHECK(TestGDScriptLanguageProtocolInitializer::get_session(connected_client_id).is_null());

		REQUIRE(TestGDScriptLanguageProtocolInitializer::queue_transport_event(GDScriptLanguageTransport::Event(GDScriptLanguageTransport::EVENT_MESSAGE, original_client_id, "pending")));
		proto->notify_client("test/pending", Dictionary(), original_client_id);
		CHECK_GT(TestGDScriptLanguageProtocolInitializer::get_pending_transport_event_count(), 0);
		CHECK_GT(TestGDScriptLanguageProtocolInitializer::get_pending_transport_response_count(), 0);

		proto->begin_shutdown();
		proto->stop();
		CHECK_FALSE(TestGDScriptLanguageProtocolInitializer::is_transport_accepting());
		CHECK_EQ(TestGDScriptLanguageProtocolInitializer::get_pending_transport_event_count(), 0);
		CHECK_EQ(TestGDScriptLanguageProtocolInitializer::get_pending_transport_response_count(), 0);
		CHECK_EQ(TestGDScriptLanguageProtocolInitializer::get_client_count(), 0);
		CHECK(service->get_session(original_session_id).is_null());

		original_session.unref();
		connected_session.unref();
		service.unref();
		memdelete(proto);
		CHECK(GDScriptLanguageProtocol::get_singleton() == nullptr);
		finish_language();
	}

	TEST_CASE("[analysis_session][utf16_positions]") {
		const String text = "a" + String::chr(0x1f600) + "\tb\r\nlast";

		CHECK_EQ(GDScriptAnalysisSession::position_to_offset(text, LSP::Position(0, 0)), 0);
		CHECK_EQ(GDScriptAnalysisSession::position_to_offset(text, LSP::Position(0, 1)), 1);
		CHECK_EQ(GDScriptAnalysisSession::position_to_offset(text, LSP::Position(0, 2)), 1); // Inside the surrogate pair.
		CHECK_EQ(GDScriptAnalysisSession::position_to_offset(text, LSP::Position(0, 3)), 2);
		CHECK_EQ(GDScriptAnalysisSession::position_to_offset(text, LSP::Position(0, 4)), 3); // A tab is one UTF-16 code unit.
		CHECK_EQ(GDScriptAnalysisSession::position_to_offset(text, LSP::Position(0, 5)), 4); // CRLF starts after the line content.
		CHECK_EQ(GDScriptAnalysisSession::position_to_offset(text, LSP::Position(0, 999)), 4);
		CHECK_EQ(GDScriptAnalysisSession::position_to_offset(text, LSP::Position(1, 0)), 6);
		CHECK_EQ(GDScriptAnalysisSession::position_to_offset(text, LSP::Position(1, 4)), 10);
		CHECK_EQ(GDScriptAnalysisSession::position_to_offset(text, LSP::Position(1, 999)), 10);
		CHECK_EQ(GDScriptAnalysisSession::position_to_offset(text, LSP::Position(999, 0)), text.length());
		CHECK_EQ(GDScriptAnalysisSession::position_to_offset(text, LSP::Position(-1, -1)), 0);

		CHECK_EQ(GDScriptAnalysisSession::offset_to_position(text, 1), LSP::Position(0, 1));
		CHECK_EQ(GDScriptAnalysisSession::offset_to_position(text, 2), LSP::Position(0, 3));
		CHECK_EQ(GDScriptAnalysisSession::offset_to_position(text, 3), LSP::Position(0, 4));
		CHECK_EQ(GDScriptAnalysisSession::offset_to_position(text, 4), LSP::Position(0, 5));
		CHECK_EQ(GDScriptAnalysisSession::offset_to_position(text, 5), LSP::Position(0, 5));
		CHECK_EQ(GDScriptAnalysisSession::offset_to_position(text, 6), LSP::Position(1, 0));
		CHECK_EQ(GDScriptAnalysisSession::offset_to_position(text, 999), LSP::Position(1, 4));
		CHECK_EQ(GDScriptAnalysisSession::offset_to_position(text, -1), LSP::Position(0, 0));

		CHECK_EQ(GDScriptAnalysisSession::lsp_to_codepoint_position(text, LSP::Position(0, 3)), LSP::Position(0, 2));
		CHECK_EQ(GDScriptAnalysisSession::lsp_to_codepoint_position(text, LSP::Position(0, 2)), LSP::Position(0, 1));
		CHECK_EQ(GDScriptAnalysisSession::lsp_to_codepoint_position(text, LSP::Position(1, 999)), LSP::Position(1, 4));
		CHECK_EQ(GDScriptAnalysisSession::codepoint_to_lsp_position(text, LSP::Position(0, 2)), LSP::Position(0, 3));
		CHECK_EQ(GDScriptAnalysisSession::codepoint_to_lsp_position(text, LSP::Position(1, 4)), LSP::Position(1, 4));
		CHECK_EQ(GDScriptAnalysisSession::codepoint_to_lsp_position(text, LSP::Position(999, 0)), LSP::Position(1, 4));

		for (int offset = 0; offset <= text.length(); offset++) {
			const LSP::Position lsp_position = GDScriptAnalysisSession::offset_to_position(text, offset);
			const int normalized_offset = GDScriptAnalysisSession::position_to_offset(text, lsp_position);
			CHECK_EQ(normalized_offset, offset == 5 ? 4 : offset);
		}
	}

	TEST_CASE("[Editor][workspace] Editor edits target the unique open document, not the last RPC client") {
		GDScriptLanguageProtocol *proto = initialize(root);
		TestGDScriptLanguageProtocolInitializer::open_transport();
		const int owner_id = TestGDScriptLanguageProtocolInitializer::get_active_client_id();
		const int other_id = TestGDScriptLanguageProtocolInitializer::setup_client();
		Ref<GDScriptAnalysisSession> owner = proto->get_analysis_session(owner_id);
		Ref<GDScriptAnalysisSession> other = proto->get_analysis_session(other_id);
		const String path = "res://lsp/local_variables.gd";
		const String source = "extends Node\n\nfunc existing_callback():\n\tpass\n";
		REQUIRE(owner->open_document(path, source) == OK);
		REQUIRE(other->get_parse_result(path)); // A disk cache entry is not an open buffer.
		const Ref<Script> script = ResourceLoader::load(path, "GDScript");
		REQUIRE(script.is_valid());
		Node *target = memnew(Node);
		target->set_script(script);
		const Ref<GDScriptWorkspace> workspace = proto->get_workspace();
		workspace->call("apply_new_signal", target, "existing_callback", PackedStringArray());
		CHECK_EQ(TestGDScriptLanguageProtocolInitializer::get_pending_transport_response_count(), 0);

		const String notification = R"({"jsonrpc":"2.0","method":"test/noop","params":{}})";
		REQUIRE(TestGDScriptLanguageProtocolInitializer::queue_transport_event(GDScriptLanguageTransport::Event(GDScriptLanguageTransport::EVENT_MESSAGE, other_id, notification)));
		proto->poll_main_thread(100000);
		CHECK_EQ(TestGDScriptLanguageProtocolInitializer::get_active_client_id(), LSP_NO_CLIENT);
		workspace->call("apply_new_signal", target, "new_callback", PackedStringArray());
		int recipient = LSP_NO_CLIENT;
		String request;
		CHECK(TestGDScriptLanguageProtocolInitializer::pop_transport_response(recipient, request));
		CHECK_EQ(recipient, owner_id);
		CHECK(request.contains("workspace/applyEdit"));
		CHECK(request.contains("func new_callback("));

		REQUIRE(other->open_document(path, source) == OK);
		ERR_PRINT_OFF;
		workspace->call("apply_new_signal", target, "ambiguous_callback", PackedStringArray());
		ERR_PRINT_ON;
		CHECK_EQ(TestGDScriptLanguageProtocolInitializer::get_pending_transport_response_count(), 0);
		CHECK(other->close_document(path) == OK);
		CHECK(owner->close_document(path) == OK);
		workspace->call("apply_new_signal", target, "closed_callback", PackedStringArray());
		CHECK_EQ(TestGDScriptLanguageProtocolInitializer::get_pending_transport_response_count(), 0);
		memdelete(target);
		memdelete(proto);
		finish_language();
	}

	TEST_CASE("[workspace] Signature help uses only the requesting client's Markdown capabilities") {
		GDScriptLanguageProtocol *proto = initialize(root);
		const int client_id = TestGDScriptLanguageProtocolInitializer::get_active_client_id();
		TestGDScriptLanguageProtocolInitializer::allow_markdown_tag(client_id, "span");
		Ref<GDScriptAnalysisSession> session = proto->get_analysis_session(client_id);
		const String path = "res://lsp/signature_markup.gd";
		const String source = "extends Node\n\n## [color=red]example[/color]\nfunc example():\n\tpass\n\nfunc caller():\n\texample()\n";
		REQUIRE(session->open_document(path, source) == OK);
		Ref<GDScriptWorkspace> workspace = proto->get_workspace();
		LSP::TextDocumentPositionParams params;
		params.textDocument.uri = workspace->get_file_uri(path);
		params.position = LSP::Position(7, 9); // Immediately after the opening parenthesis.
		LSP::SignatureHelp client_help;
		REQUIRE(workspace->resolve_signature(params, client_help) == OK);
		CHECK(client_help.signatures[0].documentation.value.contains("<span style=\"color:#ff0000\">example</span>"));
		LSP::SignatureHelp session_help;
		REQUIRE(workspace->resolve_signature(session, params, {}, session_help) == OK);
		CHECK_FALSE(session_help.signatures[0].documentation.value.contains("<span"));
		CHECK(session_help.signatures[0].documentation.value.contains("example"));
		memdelete(proto);
		finish_language();
	}

	TEST_CASE("[analysis_session][tcp_client_isolation]") {
		GDScriptLanguageProtocol *proto = initialize(root);
		REQUIRE(proto);
		const int first_client_id = TestGDScriptLanguageProtocolInitializer::get_active_client_id();
		const int second_client_id = TestGDScriptLanguageProtocolInitializer::setup_client();
		Ref<GDScriptAnalysisSession> first = TestGDScriptLanguageProtocolInitializer::get_session(first_client_id);
		Ref<GDScriptAnalysisSession> second = TestGDScriptLanguageProtocolInitializer::get_session(second_client_id);
		REQUIRE(first.is_valid());
		REQUIRE(second.is_valid());
		const uint64_t first_session_id = first->get_session_id();
		const uint64_t second_session_id = second->get_session_id();

		Ref<GDScriptWorkspace> workspace = proto->get_workspace();
		const String path = "res://lsp/tcp_session_isolation.gd";
		const String uri = workspace->get_file_uri(path);
		CHECK_EQ(workspace->get_file_path(uri), path);
		const String valid_source = "extends Node\nvar value: int = 1\n";
		const String invalid_source = "extends Node\nvar value: int =\n";

		Dictionary first_document;
		first_document["uri"] = uri;
		first_document["languageId"] = "gdscript";
		first_document["version"] = 1;
		first_document["text"] = valid_source;
		Dictionary first_open;
		first_open["textDocument"] = first_document;
		CHECK_EQ(proto->lsp_did_open(first, first_open, first_client_id), OK);
		REQUIRE(first->get_document(path));
		CHECK_EQ(first->get_document(path)->text, valid_source);
		CHECK_EQ(first->get_document(path)->revision, first->get_revision());

		Dictionary second_document;
		second_document["uri"] = uri;
		second_document["languageId"] = "gdscript";
		second_document["version"] = 1;
		second_document["text"] = invalid_source;
		Dictionary second_open;
		second_open["textDocument"] = second_document;
		CHECK_EQ(proto->lsp_did_open(second, second_open, second_client_id), OK);
		REQUIRE(second->get_document(path));
		CHECK_EQ(second->get_document(path)->text, invalid_source);
		CHECK_EQ(second->get_document(path)->revision, second->get_revision());
		CHECK_NE(first->get_parse_result(path), second->get_parse_result(path));
		CHECK(first->get_diagnostics(path).is_empty());
		CHECK_FALSE(second->get_diagnostics(path).is_empty());

		Dictionary change_document;
		change_document["uri"] = uri;
		change_document["version"] = 2;
		Dictionary change_event;
		change_event["text"] = invalid_source;
		Array changes;
		changes.push_back(change_event);
		Dictionary change_params;
		change_params["textDocument"] = change_document;
		change_params["contentChanges"] = changes;
		const uint64_t first_revision = first->get_revision();
		CHECK_EQ(proto->lsp_did_change(first, change_params, first_client_id), OK);
		REQUIRE(first->get_document(path));
		CHECK_GT(first->get_revision(), first_revision);
		CHECK_EQ(first->get_document(path)->revision, first->get_revision());
		CHECK_FALSE(first->get_diagnostics(path).is_empty());
		CHECK_EQ(second->get_document(path)->text, invalid_source);
		CHECK_EQ(second->get_document(path)->revision, second->get_revision());

		CHECK_EQ(proto->lsp_did_close(first, first_open), OK);
		CHECK_FALSE(first->has_document(path));
		CHECK(second->has_document(path));

		CHECK(TestGDScriptLanguageProtocolInitializer::remove_client(first_client_id));
		CHECK(proto->get_analysis_service()->get_session(first_session_id).is_null());
		CHECK(TestGDScriptLanguageProtocolInitializer::remove_client(second_client_id));
		CHECK(proto->get_analysis_service()->get_session(second_session_id).is_null());
		first.unref();
		second.unref();
		finish_language();
	}

	TEST_CASE("[analysis_session][independent_document_lifecycle]") {
		GDScriptLanguageProtocol *proto = initialize(root);
		REQUIRE(proto);
		Ref<GDScriptAnalysisService> service = proto->get_analysis_service();
		Ref<GDScriptAnalysisSession> first = service->create_session();
		Ref<GDScriptAnalysisSession> second = service->create_session();
		const String path = "res://lsp/analysis_session_test.gd";
		const String valid_source = "extends Node\nvar value: int = 1\n";
		const String invalid_source = "extends Node\nvar value: int =\n";

		Array diagnostics;
		CHECK_EQ(service->open_document(first->get_session_id(), path, valid_source, LSP::LanguageId::GDSCRIPT, 7, diagnostics), OK);
		CHECK(diagnostics.is_empty());
		const GDScriptAnalysisSession::DocumentState *first_state = first->get_document(path);
		REQUIRE(first_state);
		CHECK_EQ(first_state->source_state, GDScriptAnalysisSession::SOURCE_STATE_OPEN_DOCUMENT);
		CHECK_EQ(first_state->text, valid_source);
		CHECK_EQ(first_state->sha256, valid_source.sha256_text());
		CHECK_EQ(first_state->client_version, 7);
		CHECK_EQ(first_state->revision, first->get_revision());
		const uint64_t first_revision = first_state->revision;
		ExtendGDScriptParser *first_parser = first->get_parse_result(path);
		REQUIRE(first_parser);

		CHECK_EQ(service->open_document(second->get_session_id(), path, invalid_source, LSP::LanguageId::GDSCRIPT, 1, diagnostics), OK);
		CHECK_FALSE(diagnostics.is_empty());
		ExtendGDScriptParser *second_parser = second->get_parse_result(path);
		REQUIRE(second_parser);
		CHECK_EQ(second->get_document(path)->revision, second->get_revision());
		CHECK_NE(first_parser, second_parser);
		CHECK_EQ(first->get_document(path)->sha256, valid_source.sha256_text());
		CHECK_EQ(second->get_document(path)->sha256, invalid_source.sha256_text());

		CHECK_EQ(service->change_document(first->get_session_id(), path, invalid_source, 3, diagnostics), OK);
		CHECK_FALSE(diagnostics.is_empty());
		first_state = first->get_document(path);
		REQUIRE(first_state);
		CHECK_GT(first_state->revision, first_revision);
		CHECK_EQ(first_state->revision, first->get_revision());
		CHECK_EQ(first_state->client_version, 3);
		CHECK_EQ(first_state->sha256, invalid_source.sha256_text());

		const uint64_t changed_revision = first->get_revision();
		CHECK_EQ(service->close_document(first->get_session_id(), path), OK);
		CHECK_GT(first->get_revision(), changed_revision);
		CHECK_FALSE(first->has_document(path));
		CHECK_EQ(first->get_cached_parser_count(), 0);

		CHECK_EQ(service->open_document(first->get_session_id(), path, valid_source, LSP::LanguageId::GDSCRIPT, 8, diagnostics), OK);
		CHECK_GT(first->get_document(path)->revision, changed_revision);

		const String disk_path = "res://lsp/local_variables.gd";
		const uint64_t revision_before_disk_parse = first->get_revision();
		REQUIRE(first->get_parse_result(disk_path));
		REQUIRE(first->get_document(disk_path));
		CHECK_EQ(first->get_document(disk_path)->source_state, GDScriptAnalysisSession::SOURCE_STATE_DISK);
		CHECK_EQ(first->get_revision(), revision_before_disk_parse);
		CHECK_EQ(first->get_document(path)->revision, revision_before_disk_parse);
		first->clear_transient_parsers();
		CHECK_FALSE(first->has_document(disk_path));

		CHECK(service->remove_session(first->get_session_id()));
		CHECK(service->remove_session(second->get_session_id()));
		first.unref();
		second.unref();
		service.unref();
		finish_language();
	}

	TEST_CASE("[analysis_session][destroy_cached_transient_parsers]") {
		GDScriptLanguageProtocol *proto = initialize(root);
		REQUIRE(proto);
		Ref<GDScriptAnalysisService> service = proto->get_analysis_service();
		Ref<GDScriptAnalysisSession> session = service->create_session();
		const uint64_t session_id = session->get_session_id();
		const ObjectID instance_id = session->get_instance_id();
		const String disk_path = "res://lsp/local_variables.gd";
		REQUIRE(session->get_parse_result(disk_path));
		CHECK_GT(session->get_cached_parser_count(), 0);
		REQUIRE(session->get_document(disk_path));
		CHECK_EQ(session->get_document(disk_path)->source_state, GDScriptAnalysisSession::SOURCE_STATE_DISK);

		// Leave the transient parser cached so destruction exercises both maps.
		CHECK(service->remove_session(session_id));
		session.unref();
		CHECK(ObjectDB::get_instance(instance_id) == nullptr);
		CHECK(service->get_session(session_id).is_null());
		service.unref();
		finish_language();
	}

	TEST_CASE("[workspace][resolve_symbol]") {
		EditorFileSystem *efs = memnew(EditorFileSystem);
		GDScriptLanguageProtocol *proto = initialize(root);
		REQUIRE(proto);
		Ref<GDScriptWorkspace> workspace = GDScriptLanguageProtocol::get_singleton()->get_workspace();

		{
			String path = "res://lsp/local_variables.gd";
			assert_no_errors_in(path);
			String uri = workspace->get_file_uri(path);
			Vector<InlineTestData> all_test_data = read_tests(path);
			SUBCASE("Can get correct ranges for public variables") {
				Vector<InlineTestData> test_data = filter_ref_towards(all_test_data, "member");
				test_resolve_symbols(uri, test_data, all_test_data);
			}
			SUBCASE("Can get correct ranges for local variables") {
				Vector<InlineTestData> test_data = filter_ref_towards(all_test_data, "test");
				test_resolve_symbols(uri, test_data, all_test_data);
			}
			SUBCASE("Can get correct ranges for local parameters") {
				Vector<InlineTestData> test_data = filter_ref_towards(all_test_data, "arg");
				test_resolve_symbols(uri, test_data, all_test_data);
			}
		}

		SUBCASE("Can get correct ranges for indented variables") {
			String path = "res://lsp/indentation.gd";
			assert_no_errors_in(path);
			String uri = workspace->get_file_uri(path);
			Vector<InlineTestData> all_test_data = read_tests(path);
			test_resolve_symbols(uri, all_test_data, all_test_data);
		}

		SUBCASE("Can get correct ranges for scopes") {
			String path = "res://lsp/scopes.gd";
			assert_no_errors_in(path);
			String uri = workspace->get_file_uri(path);
			Vector<InlineTestData> all_test_data = read_tests(path);
			test_resolve_symbols(uri, all_test_data, all_test_data);
		}

		SUBCASE("Can get correct ranges for lambda") {
			String path = "res://lsp/lambdas.gd";
			assert_no_errors_in(path);
			String uri = workspace->get_file_uri(path);
			Vector<InlineTestData> all_test_data = read_tests(path);
			test_resolve_symbols(uri, all_test_data, all_test_data);
		}

		SUBCASE("Can get correct ranges for inner class") {
			String path = "res://lsp/class.gd";
			assert_no_errors_in(path);
			String uri = workspace->get_file_uri(path);
			Vector<InlineTestData> all_test_data = read_tests(path);
			test_resolve_symbols(uri, all_test_data, all_test_data);
		}

		SUBCASE("Can get correct ranges for inner class") {
			String path = "res://lsp/enums.gd";
			assert_no_errors_in(path);
			String uri = workspace->get_file_uri(path);
			Vector<InlineTestData> all_test_data = read_tests(path);
			test_resolve_symbols(uri, all_test_data, all_test_data);
		}

		SUBCASE("Can get correct ranges for shadowing & shadowed variables") {
			String path = "res://lsp/shadowing_initializer.gd";
			assert_no_errors_in(path);
			String uri = workspace->get_file_uri(path);
			Vector<InlineTestData> all_test_data = read_tests(path);
			test_resolve_symbols(uri, all_test_data, all_test_data);
		}

		SUBCASE("Can get correct ranges for properties and getter/setter") {
			String path = "res://lsp/properties.gd";
			assert_no_errors_in(path);
			String uri = workspace->get_file_uri(path);
			Vector<InlineTestData> all_test_data = read_tests(path);
			test_resolve_symbols(uri, all_test_data, all_test_data);
		}

		memdelete(efs);
		finish_language();
	}
	TEST_CASE("[workspace][document_symbol]") {
		EditorFileSystem *efs = memnew(EditorFileSystem);
		GDScriptLanguageProtocol *proto = initialize(root);
		REQUIRE(proto);

		SUBCASE("selectionRange of root class must be inside range") {
			LocalVector<String> paths = {
				"res://lsp/first_line_comment.gd", // Comment on first line
				"res://lsp/first_line_class_name.gd", // class_name (and thus selection range) before extends
			};

			for (const String &path : paths) {
				assert_no_errors_in(path);
				ExtendGDScriptParser *parser = GDScriptLanguageProtocol::get_singleton()->get_parse_result(path);
				REQUIRE(parser);
				LSP::DocumentSymbol cls = parser->get_symbols();

				REQUIRE(((cls.range.start.line == cls.selectionRange.start.line && cls.range.start.character <= cls.selectionRange.start.character) || (cls.range.start.line < cls.selectionRange.start.line)));
				REQUIRE(((cls.range.end.line == cls.selectionRange.end.line && cls.range.end.character >= cls.selectionRange.end.character) || (cls.range.end.line > cls.selectionRange.end.line)));
			}
		}

		SUBCASE("Documentation is correctly set") {
			String path = "res://lsp/doc_comments.gd";
			assert_no_errors_in(path);
			ExtendGDScriptParser *parser = GDScriptLanguageProtocol::get_singleton()->get_parse_result(path);
			REQUIRE(parser);
			LSP::DocumentSymbol cls = parser->get_symbols();
			REQUIRE(cls.documentation.contains("brief"));
			REQUIRE(cls.documentation.contains("description"));
			REQUIRE(cls.documentation.contains("t1"));
			REQUIRE(cls.documentation.contains("t2"));
			REQUIRE(cls.documentation.contains("t3"));
		}

		memdelete(efs);
		finish_language();
	}

	TEST_CASE("BBCode to markdown conversion") {
		// This tests the conversion from BBCode docstrings to the markdown markup sent to
		// the LSP client on documentation requests

		// Basic formatting
		CHECK_EQ(LSP::marked_documentation("[b]bold[/b]", {}), "**bold**");
		CHECK_EQ(LSP::marked_documentation("[i]italic[/i]", {}), "*italic*");
		CHECK_EQ(LSP::marked_documentation("[u]underline[/u]", {}), "__underline__");
		CHECK_EQ(LSP::marked_documentation("[s]strikethrough[/s]", {}), "~~strikethrough~~");
		CHECK_EQ(LSP::marked_documentation("[code]code[/code]", {}), "`code`");
		CHECK_EQ(LSP::marked_documentation("[kbd]Ctrl + S[/kbd]", {}), "`Ctrl + S`");

		// Line breaks. We insert paragraphs for [br] because the BBCode to
		// markdown conversion function simply makes the conversion line-wise and
		// we don't distinguish markdown inline elements and blocks.
		CHECK_EQ(LSP::marked_documentation("Line1[br]Line2", {}), "Line1\n\nLine2");

		// These tags (center, font) aren't supported in markdown and should be stripped.
		CHECK_EQ(LSP::marked_documentation("[center]Centered text[/center]", {}), "Centered text");
		CHECK_EQ(LSP::marked_documentation("[font=Arial]Arial text[/font]", {}), "Arial text");

		// [color] for incapable clients is stripped
		CHECK_EQ(LSP::marked_documentation("[color=red]red text[/color]", {}), "red text");

		// [color] tag for capable clients is converted to span
		HashSet<String> span_allowed_tags = { "span" };
		CHECK_EQ(LSP::marked_documentation("[color=red]red text[/color]", span_allowed_tags), "<span style=\"color:#ff0000\">red text</span>");
		CHECK_EQ(LSP::marked_documentation("[color=#ff0000]red text[/color]", span_allowed_tags), "<span style=\"color:#ff0000\">red text</span>");
		CHECK_EQ(LSP::marked_documentation("[color=#ff0000ff]red text[/color]", span_allowed_tags), "<span style=\"color:#ff0000ff\">red text</span>");
		CHECK_EQ(LSP::marked_documentation("[color=red]r[/color] and [color=blue]b[/color]", span_allowed_tags), "<span style=\"color:#ff0000\">r</span> and <span style=\"color:#0000ff\">b</span>");
		CHECK_EQ(LSP::marked_documentation("[color=lobster]invalid color name[/color]", span_allowed_tags), "invalid color name");
		CHECK_EQ(LSP::marked_documentation("[color=#zzzzzz]invalid color hex[/color]", span_allowed_tags), "invalid color hex");
		CHECK_EQ(LSP::marked_documentation("[color=#ff0000\"> <script>malicious code</script>]no escaping[/color]", span_allowed_tags), "no escaping");

		// The following tests are for all the link patterns specific to Godot's built-in docs that we render as inline code.
		CHECK_EQ(LSP::marked_documentation("Class link: [Node2D], [Sprite2D]", {}), "Class link: `Node2D`, `Sprite2D`");
		CHECK_EQ(LSP::marked_documentation("Single class [RigidBody2D]", {}), "Single class `RigidBody2D`");
		CHECK_EQ(LSP::marked_documentation("[method Node2D.set_position]", {}), "`Node2D.set_position`");
		CHECK_EQ(LSP::marked_documentation("[member Node2D.position]", {}), "`Node2D.position`");
		CHECK_EQ(LSP::marked_documentation("[signal Node.ready]", {}), "`Node.ready`");
		CHECK_EQ(LSP::marked_documentation("[constant Color.RED]", {}), "`Color.RED`");
		CHECK_EQ(LSP::marked_documentation("[enum Node.ProcessMode]", {}), "`Node.ProcessMode`");
		CHECK_EQ(LSP::marked_documentation("[annotation @GDScript.@export]", {}), "`@GDScript.@export`");
		CHECK_EQ(LSP::marked_documentation("[constructor Vector2.Vector2]", {}), "`Vector2.Vector2`");
		CHECK_EQ(LSP::marked_documentation("[operator Vector2.operator +]", {}), "`Vector2.operator +`");
		CHECK_EQ(LSP::marked_documentation("[theme_item Button.font]", {}), "`Button.font`");
		CHECK_EQ(LSP::marked_documentation("[param delta]", {}), "`delta`");

		// Markdown links
		CHECK_EQ(LSP::marked_documentation("[url=https://godotengine.org]link to Godot Engine[/url]", {}),
				"[link to Godot Engine](https://godotengine.org)");
		CHECK_EQ(LSP::marked_documentation("[url]https://godotengine.org/[/url]", {}),
				"[https://godotengine.org/](https://godotengine.org/)");

		// Code listings
		CHECK_EQ(LSP::marked_documentation("[codeblock]\nfunc test():\n    print(\"Hello, Godot!\")\n[/codeblock]", {}),
				"```gdscript\nfunc test():\n    print(\"Hello, Godot!\")\n```");
		CHECK_EQ(LSP::marked_documentation("[codeblock lang=csharp]\npublic void Test()\n{\n    GD.Print(\"Hello, Godot!\");\n}\n[/codeblock]", {}),
				"```csharp\npublic void Test()\n{\n    GD.Print(\"Hello, Godot!\");\n}\n```");
		// Code listings with multiple languages (the codeblocks tag is used in the built-in reference)
		// When [codeblocks] is used, we only convert the [gdscript] tag to a code block like the built-in editor.
		// NOTE: There is always a GDScript code listing in the built-in class reference.
		CHECK_EQ(LSP::marked_documentation("[codeblocks]\n[gdscript]\nprint(hash(\"a\")) # Prints 177670\n[/gdscript]\n[csharp]\nGD.Print(GD.Hash(\"a\")); // Prints 177670\n[/csharp]\n[/codeblocks]", {}),
				"```gdscript\nprint(hash(\"a\")) # Prints 177670\n```\n");
		// Indentation and brackets inside the [gdscript] listing must be preserved.
		CHECK_EQ(LSP::marked_documentation("[codeblocks]\n[gdscript]\nfunc test(arr):\n\tfor i in 3:\n\t\tprint(arr[i])\n[/gdscript]\n[csharp]\npublic void Test()\n{\n}\n[/csharp]\n[/codeblocks]", {}),
				"```gdscript\nfunc test(arr):\n\tfor i in 3:\n\t\tprint(arr[i])\n```\n");

		// lb and rb are used to insert literal square brackets in markdown.
		CHECK_EQ(LSP::marked_documentation("[lb]literal brackets[rb]", {}), "\\[literal brackets\\]");
		CHECK_EQ(LSP::marked_documentation("[lb]literal[rb] with [ClassName]", {}), "\\[literal\\] with `ClassName`");

		// We have to be careful that different patterns don't conflict with each
		// other, especially with urls that use brackets in markdown.
		CHECK_EQ(LSP::marked_documentation("Class [Sprite2D] with [url=https://godotengine.org]link[/url]", {}),
				"Class `Sprite2D` with [link](https://godotengine.org)");
	}
	TEST_CASE("get_symbol_name_under_position") {
		const String code = U"we_do	suPPort Unicöde  and @annotations, numb3rs \n0nly for-continuation #comment\n@start@\na\n b \n";
		const HashMap<String, LSP::Range> symbols = {
			{ "we_do", LSP::Range(0, 0, 0, 5) },
			{ U"suPPort", LSP::Range(0, 6, 0, 13) },
			{ U"Unicöde", LSP::Range(0, 14, 0, 21) },
			{ U"and", LSP::Range(0, 23, 0, 26) },
			{ "@annotations", LSP::Range(0, 27, 0, 39) },
			{ U"numb3rs", LSP::Range(0, 41, 0, 48) },
			{ U"nly", LSP::Range(1, 1, 1, 4) },
			{ U"for", LSP::Range(1, 5, 1, 8) },
			{ U"continuation", LSP::Range(1, 9, 1, 21) },
			{ U"comment", LSP::Range(1, 23, 1, 30) },
			{ U"@start", LSP::Range(2, 0, 2, 6) },
			{ U"a", LSP::Range(3, 0, 3, 1) },
			{ U"b", LSP::Range(4, 1, 4, 2) },
		};

		ExtendGDScriptParser *parser = memnew(ExtendGDScriptParser);
		parser->parse(code, "res://dummy.gd");

		for (KeyValue<String, LSP::Range> symbol : symbols) {
			for (int i = symbol.value.start.character; i <= symbol.value.end.character; i++) {
				LSP::Range range;
				const String symbol_name = parser->get_symbol_name_under_position(LSP::Position(symbol.value.start.line, i), range);

				CHECK_EQ(symbol.key, symbol_name);
				CHECK_EQ(range, symbol.value);
			}
		}

		memdelete(parser);
	}
}

} // namespace GDScriptTests

#endif // GDSCRIPT_NO_LSP

#endif // TOOLS_ENABLED
