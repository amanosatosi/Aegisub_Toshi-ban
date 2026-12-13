// Copyright (c) 2026, Aegisub Project. Distributed under the ISC license.
#include "mangetsu_style_metadata.h"
#include "mangetsu_metadata.h"
#include "ass_dialogue.h"
#include "ass_file.h"
#include "ass_style.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <locale>
#include <memory>
#include <sstream>
#include <stdexcept>

namespace mangetsu {
namespace {
std::string Trim(std::string const& s) {
	auto first = s.find_first_not_of(" \t\r\n");
	return first == s.npos ? "" : s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
}
std::string Hex(unsigned value, int width) {
	std::ostringstream out;
	out << "&H" << std::uppercase << std::hex << std::setw(width) << std::setfill('0') << value << '&';
	return out.str();
}
bool Color(std::string text, unsigned max, std::string& result) {
	text = Trim(text);
	if (!text.empty() && text[0] == '$') {
		auto name = text.substr(1);
		std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return c >= 'A' && c <= 'Z' ? c + 'a' - 'A' : c; });
		if (max != 255 && (name == "white" || name == "siro" || name == "shiro")) { result = Hex(0xFFFFFF, 6); return true; }
		if (max != 255 && (name == "black" || name == "kuro")) { result = Hex(0, 6); return true; }
		if (max == 255 && !name.empty() && name.find_first_not_of("0123456789") == name.npos) {
			try { auto n = std::stoul(name); if (n <= 255) { result = Hex(static_cast<unsigned>(n), 2); return true; } } catch (...) { }
		}
		return false;
	}
	if (text.size() >= 2 && text[0] == '&' && (text[1] == 'H' || text[1] == 'h')) text.erase(0, 2);
	if (!text.empty() && text.back() == '&') text.pop_back();
	if (text.empty() || text.find_first_not_of("0123456789abcdefABCDEF") != text.npos) return false;
	try {
		auto value = std::stoul(text, nullptr, 16);
		if (value > max) return false;
		result = Hex(static_cast<unsigned>(value), max == 255 ? 2 : 6);
		return true;
	} catch (...) { return false; }
}
StyleValues Defaults(AssStyle const& style, int wrap) {
	StyleValues v;
	for (auto key : {"furi", "furiap"}) v[key].value = "1";
	for (auto key : {"furisx", "furisy"}) v[key].value = "50";
	for (auto key : {"furifsp", "furistyle", "furiplaceauto", "furichangepos", "vert", "vtype", "vdir", "vsp", "vcolsp"}) v[key].value = "0";
	v["furipos"].value = "0,0";
	v["furim"].value = "0,0";
	v["q"].value = std::to_string(std::max(0, std::min(3, wrap)));
	v["ta"].value = std::to_string(std::clamp(style.alignment, 1, 9));
	v["box"].value = style.borderstyle == 4 ? "1" : "0";
	v["boxr"].value = "0";
	v["bbs"].value = "0";
	v["boxp"].value = "0,0,0,0";
	for (int layer = 1; layer <= 10; ++layer) {
		auto n = std::to_string(layer);
		v[n + "bsx"].value = v[n + "bsy"].value = StyleNumber(layer == 1 ? style.outline_w : 0);
		v[n + "bc"].value = style.outline.GetAssOverrideFormatted();
		v[n + "ba"].value = Hex(style.outline.a, 2);
		v[n + "bsc"].value = style.outline.GetAssOverrideFormatted();
		v[n + "bblur"].value = v[n + "bbe"].value = "0";
	}
	return v;
}
struct Token { size_t start, end; std::string text; };
// Only append inside a complete, unambiguous final override block. Malformed
// hand-written text stays byte-for-byte intact; put the new assignment in a
// separate metadata declaration instead.
bool Appendable(std::string const& text) {
	bool open = false;
	int parentheses = 0;
	if (text.empty() || text.back() != '}') return false;
	for (char c : text) {
		if (c == '{') { if (open) return false; open = true; parentheses = 0; }
		else if (c == '}') { if (!open || parentheses) return false; open = false; }
		else if (open && c == '(') ++parentheses;
		else if (open && c == ')') { if (!parentheses) return false; --parentheses; }
	}
	return !open;
}
std::vector<Token> Tokens(std::string const& text) {
	std::vector<Token> result;
	for (size_t open = text.find('{'); open != text.npos; open = text.find('{', open)) {
		auto close = text.find('}', open + 1);
		if (close == text.npos) break; // Leave malformed blocks untouched.
		if (text.find('{', open + 1) < close) { open = close + 1; continue; }
		for (auto pos = text.find('\\', open + 1); pos < close;) {
			auto end = pos + 1;
			int depth = 0;
			for (; end < close; ++end) {
				if (text[end] == '(') ++depth;
				else if (text[end] == ')' && depth) --depth;
				else if (text[end] == '\\' && !depth) break;
			}
			result.push_back({pos, end, text.substr(pos + 1, end - pos - 1)});
			pos = end;
		}
		open = close + 1;
	}
	return result;
}
bool Number(std::string arg, double base, bool signed_value, double& value) {
	arg = Trim(arg);
	bool relative = !arg.empty() && arg[0] == '~';
	if (relative) {
		arg.erase(0, 1);
		if (arg.empty() || (arg[0] != '+' && arg[0] != '-')) return false;
	}
	relative |= !signed_value && !arg.empty() && (arg[0] == '+' || arg[0] == '-');
	if (!ParseStyleNumber(arg, value)) return false;
	if (relative) value += base;
	if (!std::isfinite(value)) return false;
	if (!signed_value) value = std::max(0.0, value);
	return true;
}
// Return canonical affected fields, not a reconstructed parser tree. Nested
// tags in transforms/gradients are never visited or mistaken for assignments.
std::map<std::string, StyleValue> Assign(Token const& token, StyleValues const& defaults, StyleValues const& current) {
	std::vector<std::string> names;
	for (auto const& entry : defaults) names.push_back(entry.first);
	names.push_back("furis");
	names.push_back("boxpx");
	names.push_back("boxpy");
	for (int n = 1; n <= 10; ++n) names.push_back(std::to_string(n) + "bs");
	std::sort(names.begin(), names.end(), [](auto const& a, auto const& b) { return a.size() > b.size(); });
	std::string key, arg;
	for (auto const& name : names) if (token.text.compare(0, name.size(), name) == 0) {
		key = name; arg = Trim(token.text.substr(name.size())); break;
	}
	if (key.empty()) return {};
	bool tuple = !arg.empty() && arg.front() == '(';
	if (tuple) {
		if (arg.back() != ')') return {};
		arg = Trim(arg.substr(1, arg.size() - 2));
	}
	std::vector<std::string> fields{key};
	if (key == "furis") fields = {"furisx", "furisy"};
	else if (key.size() >= 3 && key.substr(key.size() - 2) == "bs") fields = {key + 'x', key + 'y'};
	std::map<std::string, StyleValue> result;
	if (key == "boxp" || key == "boxpx" || key == "boxpy") {
		std::istringstream prior(current.at("boxp").value);
		std::vector<std::string> sides;
		for (std::string side; std::getline(prior, side, ',');) sides.push_back(side);
		int first = key == "boxpy" ? 2 : 0;
		int last = key == "boxpx" ? 2 : 4;
		std::istringstream input(arg);
		std::vector<std::string> parts;
		for (std::string part; std::getline(input, part, ',');) parts.push_back(Trim(part));
		if (arg.empty() || arg.back() == ',' || parts.size() != static_cast<size_t>(tuple ? last - first : 1)) return {};
		for (int index = first; index < last; ++index) {
			double base = 0, value;
			ParseStyleNumber(sides[index], base);
			if (!Number(parts[tuple ? index - first : 0], base, false, value)) return {};
			sides[index] = StyleNumber(value);
		}
		return {{"boxp", {sides[0] + ',' + sides[1] + ',' + sides[2] + ',' + sides[3], true}}};
	}
	if (key == "furipos" || key == "furim") {
		if (arg.empty()) return {{key, {defaults.at(key).value, false}}};
		auto comma = arg.find(',');
		if (comma == arg.npos || arg.find(',', comma + 1) != arg.npos) return {};
		auto prior = current.at(key).value;
		double x, y, px, py;
		ParseStyleNumber(prior.substr(0, prior.find(',')), px);
		ParseStyleNumber(prior.substr(prior.find(',') + 1), py);
		if (!Number(arg.substr(0, comma), px, true, x) || !Number(arg.substr(comma + 1), py, true, y)) return {};
		return {{key, {StyleNumber(x) + ',' + StyleNumber(y), true}}};
	}
	for (auto const& field : fields) {
		if (field == "ta" || field == "box") {
			if (tuple || arg.size() != 1) continue;
			if (field == "ta" ? (arg[0] >= '1' && arg[0] <= '9') : (arg == "0" || arg == "1"))
				result[field] = {arg, true};
			continue;
		}
		if (arg.empty()) {
			bool inherited_paint = field.find("bsc") != field.npos || field.find("bblur") != field.npos || field.find("bbe") != field.npos;
			if (field.size() >= 3 && field != "1bc" && field != "1ba" && (field.back() == 'c' || field.substr(field.size() - 2) == "ba")) inherited_paint = true;
			result[field] = {defaults.at(field).value, !inherited_paint};
			continue;
		}
		bool color = field.back() == 'c';
		bool alpha = field.size() > 2 && field.substr(field.size() - 2) == "ba";
		std::string value;
		if (color || alpha) {
			if (!Color(arg, alpha ? 255 : 0xFFFFFF, value)) return {};
		} else {
			double base = 0, number;
			ParseStyleNumber(current.at(field).value, base);
			bool integer = field == "q" || field == "vert" || field == "vtype" || field == "vdir" || field == "furi" || field == "furiap" || field == "furistyle" || field == "furiplaceauto" || field == "furichangepos";
			bool signed_value = field == "furifsp" || field == "vsp" || field == "vcolsp";
			if (integer) {
				if (!ParseStyleNumber(arg, number) || number != std::floor(number) || number < INT32_MIN || number > INT32_MAX) return {};
				if ((field == "q" || field == "vtype") && (number < 0 || number > 3)) return {};
				if ((field == "vert") && (number < 0 || number > 1)) return {};
				if ((field == "vdir" || field == "furistyle") && (number < 0 || number > 2)) return {};
				if (field == "furi" || field == "furiap" || field == "furiplaceauto") number = number != 0;
				if (field == "furichangepos") number = number == 2 ? 2 : number != 0;
			} else if (!Number(arg, base, signed_value, number)) return {};
			// Native Mangetsu limits at the referenced renderer revision.
			if (field.find("bblur") != field.npos) number = std::min(number, 100.0);
			if (field.find("bbe") != field.npos) number = std::min(std::floor(number + 0.5), 127.0);
			value = key == "furis" && field == "furisy" ? result.at("furisx").value : StyleNumber(number);
		}
		result[field] = {value, true};
	}
	return result;
}
}

std::string StyleNumber(double value) {
	std::ostringstream out;
	out.imbue(std::locale::classic());
	out << std::setprecision(15) << value;
	return out.str();
}
bool ParseStyleNumber(std::string const& text, double& value) {
	std::istringstream in(text);
	in.imbue(std::locale::classic());
	in >> value;
	if (!in || !std::isfinite(value)) return false;
	in >> std::ws;
	return in.eof();
}
AssStyle const *ResolveMetadataStyle(AssFile const& file, std::string name) {
	name.erase(0, name.find_first_not_of('*'));
	auto normalized = name;
	std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char c) { return c >= 'A' && c <= 'Z' ? c + 'a' - 'A' : c; });
	if (normalized == "default") name = "Default";
	for (auto it = file.Styles.rbegin(); it != file.Styles.rend(); ++it) if (it->name == name) return &*it;
	return nullptr;
}
std::vector<AssDialogue*> InitialMetadata(AssFile& file) {
	std::vector<AssDialogue*> result;
	for (auto& line : file.Events) {
		if (!IsMetadataComment(line)) break;
		result.push_back(&line);
	}
	return result;
}
std::vector<AssDialogue const*> InitialMetadata(AssFile const& file) {
	std::vector<AssDialogue const*> result;
	for (auto const& line : file.Events) {
		if (!IsMetadataComment(line)) break;
		result.push_back(&line);
	}
	return result;
}
std::vector<AssDialogue const*> OrderedInitialMetadata(AssFile const& file) {
	auto result = InitialMetadata(file);
	std::stable_partition(result.begin(), result.end(), [](AssDialogue const *line) { return IsStyleMetadata(*line); });
	return result;
}
int MetadataRowForSave(AssFile const& file, int row) {
	auto before = InitialMetadata(file);
	if (row < 0 || static_cast<size_t>(row) >= before.size()) return row;
	auto ordered = OrderedInitialMetadata(file);
	return static_cast<int>(std::find(ordered.begin(), ordered.end(), before[row]) - ordered.begin());
}
bool NormalizeInitialMetadata(AssFile& file) {
	auto before = InitialMetadata(file);
	auto ordered = before;
	std::stable_partition(ordered.begin(), ordered.end(), [](AssDialogue const *line) { return IsStyleMetadata(*line); });
	if (ordered == before) return false;
	file.Properties.active_row = MetadataRowForSave(file, file.Properties.active_row);
	auto boundary = std::next(file.Events.iterator_to(*before.back()));
	// Splice the same objects; selections, IDs, extradata and comment contents
	// remain intact. Callers commit the order change as part of their edit.
	for (auto line : ordered) file.Events.splice(boundary, file.Events, file.Events.iterator_to(*line));
	for (size_t row = 0; row < ordered.size(); ++row) ordered[row]->Row = static_cast<int>(row);
	return true;
}
std::set<AssDialogue const*> HiddenMetadata(AssFile const& file, bool selected, bool show) {
	if (!selected || show) return {};
	std::set<AssDialogue const*> hidden;
	for (auto line : InitialMetadata(file))
		if (IsStyleMetadata(*line)) hidden.insert(line);
	return hidden;
}
bool ImportStyleEvents(AssFile& destination, AssFile const& source, std::vector<std::string> const& styles) {
	if (&destination == &source) return false;
	std::set<AssStyle const*> selected;
	for (auto const& name : styles)
		if (auto style = ResolveMetadataStyle(source, name)) selected.insert(style);
	std::vector<AssDialogue const*> style_lines, actor_lines;
	std::set<AssStyle const*> replaced;
	auto source_header = InitialMetadata(source);
	for (auto line : source_header) {
		if (!IsStyleMetadata(*line)) actor_lines.push_back(line);
		else {
			auto source_style = ResolveMetadataStyle(source, line->Style);
			bool accepted = selected.count(source_style) != 0;
			if (accepted || HasInheritanceMarker(*line)) style_lines.push_back(line);
			if (accepted)
				if (auto style = ResolveMetadataStyle(destination, source_style->name)) replaced.insert(style);
		}
	}
	bool changed = NormalizeInitialMetadata(destination);
	// Only replace extended defaults when the source actually supplies them.
	// Unselected styles and all existing Actor Colorcoding entries survive.
	for (auto line : InitialMetadata(destination))
		if (IsStyleMetadata(*line) && replaced.count(ResolveMetadataStyle(destination, line->Style))) {
			delete line;
			changed = true;
		}
	auto copy_line = [&](AssDialogue const& source_line, auto where) {
		auto line = std::make_unique<AssDialogue>(source_line);
		// Foreign extradata IDs and runtime fold pointers belong to the source.
		line->Fold = {};
		std::vector<uint32_t> ids;
		for (auto const& data : source.GetExtradata(source_line.ExtradataIds))
			if (data.key != "_aegi_folddata") ids.push_back(destination.AddExtradata(data.key, data.value));
		line->ExtradataIds = ids;
		destination.Events.insert(where, *line.release());
		changed = true;
	};
	auto block = InitialMetadata(destination);
	auto style_end = destination.Events.begin();
	for (auto line : block) {
		if (!IsStyleMetadata(*line)) break;
		style_end = std::next(destination.Events.iterator_to(*line));
	}
	for (auto line : style_lines) copy_line(*line, style_end);
	block = InitialMetadata(destination);
	auto end = block.empty() ? destination.Events.begin() : std::next(destination.Events.iterator_to(*block.back()));
	// Keep duplicates within the imported actor sequence: later declarations
	// can deliberately override earlier ones. Reimporting an identical suffix
	// needs no additional actor declarations.
	std::vector<AssDialogue*> actors;
	for (auto line : block) if (!IsStyleMetadata(*line)) actors.push_back(line);
	bool same_suffix = actor_lines.size() <= actors.size();
	if (same_suffix) for (size_t i = 0; i < actor_lines.size(); ++i) {
		auto const& existing = *actors[actors.size() - actor_lines.size() + i];
		auto const& incoming = *actor_lines[i];
		// Remapped extradata may have different IDs; only deduplicate plain
		// comment records, without discarding any foreign metadata payload.
		if (!existing.ExtradataIds.get().empty() || !incoming.ExtradataIds.get().empty() || existing.GetEntryData() != incoming.GetEntryData()) same_suffix = false;
	}
	if (!same_suffix || std::any_of(actor_lines.begin(), actor_lines.end(),
		[](AssDialogue const *line) { return HasInheritanceMarker(*line); }))
		for (auto line : actor_lines) copy_line(*line, end);

	// Keep prior inherited batches in place. A new batch preserves source
	// order and multiplicity, including events with identical ASS fields.
	while (end != destination.Events.end() && HasInheritanceMarker(*end)) ++end;
	auto first_event = std::next(source.Events.begin(), source_header.size());
	for (auto it = first_event; it != source.Events.end(); ++it)
		if (HasInheritanceMarker(*it)) copy_line(*it, end);
	return changed;
}
bool RemoveStyleMetadata(AssFile& file, AssStyle const& style) {
	bool changed = false;
	for (auto line : InitialMetadata(file)) if (IsStyleMetadata(*line) && ResolveMetadataStyle(file, line->Style) == &style) {
		delete line;
		changed = true;
	}
	return changed;
}
StyleMetadataDraft::StyleMetadataDraft(AssFile const& file, AssStyle const& style) {
	for (auto line : InitialMetadata(file)) if (IsStyleMetadata(*line) && ResolveMetadataStyle(file, line->Style) == &style) {
		sources.push_back(line->Text);
		source_effects.push_back(line->Effect);
	}
}
void StyleMetadataDraft::Set(std::string const& property, std::optional<std::string> value) {
	changes[property] = std::move(value);
}
void StyleMetadataDraft::SetGradient(GradientTarget target, std::string tag) {
	for (auto& edit : gradients) {
		if (edit.target.kind == target.kind && edit.target.layer == target.layer && edit.target.alpha == target.alpha) {
			edit.gradient = std::move(tag);
			return;
		}
	}
	GradientEdit edit;
	edit.target = target;
	edit.gradient = std::move(tag);
	gradients.push_back(std::move(edit));
}
std::vector<std::string> StyleMetadataDraft::Texts(AssStyle const& style, int wrap) const {
	if (!Dirty()) return sources;
	auto defaults = Defaults(style, wrap), current = defaults;
	std::vector<std::string> result;
	for (auto const& source : sources) {
		std::string rewritten;
		size_t offset = 0;
		for (auto const& token : Tokens(source)) {
			auto assignments = Assign(token, defaults, current);
			auto argument = token.text.find('(');
			auto name = "\\" + token.text.substr(0, argument);
			bool edit = argument != std::string::npos && std::any_of(gradients.begin(), gradients.end(),
				[&](GradientEdit const& gradient) { return IsStyleGradientTag(name, gradient.target); });
			for (auto const& entry : assignments) { current[entry.first] = entry.second; edit |= changes.count(entry.first) != 0; }
			if (!edit) continue;
			rewritten += source.substr(offset, token.start - offset);
			for (auto const& entry : assignments) if (!changes.count(entry.first))
				rewritten += '\\' + entry.first + entry.second.value;
			offset = token.end;
		}
		rewritten += source.substr(offset);
		result.push_back(std::move(rewritten));
	}
	std::string append;
	std::string gradient_prefix;
	for (auto const& gradient : gradients) gradient_prefix += gradient.gradient;
	auto pending = changes;
	for (auto const& entry : changes) {
		if (!pending.count(entry.first) || !entry.second) continue;
		auto key = entry.first;
		if (key.back() == 'x' && (key == "furisx" || key.find("bsx") != key.npos)) {
			auto other = key.substr(0, key.size() - 1) + 'y';
			auto it = pending.find(other);
			if (it != pending.end() && it->second == entry.second) { key.pop_back(); pending.erase(it); }
		}
		append += '\\' + key + (key == "furipos" || key == "furim" || key == "boxp" ? '(' + *entry.second + ')' : *entry.second);
	}
	if (!append.empty()) {
		if (!result.empty() && Appendable(result.back()))
			result.back().insert(result.back().size() - 1, append);
		else result.push_back('{' + append + '}');
	}
	if (!gradient_prefix.empty()) {
		// Metadata uses the first valid source. Keep the existing declaration
		// count and preserve any other gradient families later in the stream.
		if (result.empty()) result.push_back("{" + gradient_prefix + "}");
		else result.front().insert(0, "{" + gradient_prefix + "}");
	}
	return result;
}
StyleValues StyleMetadataDraft::Values(AssStyle const& style, int wrap) const {
	auto defaults = Defaults(style, wrap), current = defaults;
	for (auto const& source : Texts(style, wrap)) for (auto const& token : Tokens(source))
		for (auto const& entry : Assign(token, defaults, current)) current[entry.first] = entry.second;
	// Extra layers inherit the active outline's independent color/alpha
	// channels. An unset waiting color follows the layer's active solid paint.
	for (int n = 1; n <= 10; ++n) {
		auto key = std::to_string(n);
		if (n > 1) for (auto channel : {"bc", "ba"})
			if (!current.at(key + channel).assigned) current[key + channel].value = current.at(std::string("1") + channel).value;
		if (!current.at(key + "bsc").assigned) current[key + "bsc"].value = current.at(key + "bc").value;
	}
	return current;
}
bool StyleMetadataDraft::Apply(AssFile& file, AssStyle const *source, std::string const& name, AssStyle const& style, bool copy) const {
	auto texts = Texts(style, file.GetScriptInfoAsInt("WrapStyle"));
	bool modified = NormalizeInitialMetadata(file);
	if (copy && texts.empty()) return modified;
	std::vector<AssDialogue*> targets;
	if (!copy && source) for (auto line : InitialMetadata(file))
		if (IsStyleMetadata(*line) && ResolveMetadataStyle(file, line->Style) == source) targets.push_back(line);
	for (size_t i = 0; i < texts.size(); ++i) {
		if (i < targets.size()) {
			bool rename = source && source->name != name;
			if (targets[i]->Text != texts[i] || (rename && targets[i]->Style != name)) {
				targets[i]->Text = texts[i];
				if (rename) targets[i]->Style = name;
				modified = true;
			}
		} else {
			auto line = new AssDialogue;
			line->Comment = true; line->Style = name;
			line->Effect = i < source_effects.size() ? source_effects[i] : "mangetsu-style";
			line->Text = texts[i];
			auto block = InitialMetadata(file);
			auto where = file.Events.begin();
			for (auto declaration : block) {
				if (!IsStyleMetadata(*declaration)) break;
				where = std::next(file.Events.iterator_to(*declaration));
			}
			file.Events.insert(where, *line);
			modified = true;
		}
	}
	return modified;
}
}
