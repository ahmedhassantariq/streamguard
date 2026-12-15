#include "rules.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace sg {

namespace {

std::string trim(const std::string &s)
{
	std::size_t a = 0, b = s.size();
	while (a < b && std::isspace(static_cast<unsigned char>(s[a])))
		++a;
	while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
		--b;
	return s.substr(a, b - a);
}

std::string lower(std::string s)
{
	for (char &c : s)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

// Splits a comma separated list; double quotes keep commas inside.
std::vector<std::string> splitList(const std::string &s)
{
	std::vector<std::string> out;
	std::string cur;
	bool quoted = false;
	for (char c : s) {
		if (c == '"') {
			quoted = !quoted;
			continue;
		}
		if (c == ',' && !quoted) {
			out.push_back(trim(cur));
			cur.clear();
			continue;
		}
		cur += c;
	}
	out.push_back(trim(cur));
	out.erase(std::remove(out.begin(), out.end(), std::string()), out.end());
	return out;
}

std::string stripComment(const std::string &line)
{
	bool quoted = false;
	for (std::size_t i = 0; i < line.size(); ++i) {
		if (line[i] == '"')
			quoted = !quoted;
		if (!quoted && (line[i] == '#' || line[i] == ';'))
			return line.substr(0, i);
	}
	return line;
}

bool termMatches(const std::string &term, const std::string &word)
{
	if (!term.empty() && term.back() == '*')
		return word.compare(0, term.size() - 1, term, 0, term.size() - 1) == 0 && word.size() >= term.size() - 1;
	return term == word;
}

} // namespace

std::string RuleSet::normalise(const std::string &word)
{
	std::string out;
	for (char c : word) {
		const auto u = static_cast<unsigned char>(c);
		if (u >= 0x80 || std::isalnum(u) || c == '\'' || c == '*')
			out += static_cast<char>(u >= 0x80 ? c : std::tolower(u));
	}
	return out;
}

RuleSet RuleSet::parse(const std::string &text, std::string *error)
{
	RuleSet set;
	std::istringstream in(text);
	std::string raw;
	int lineNo = 0;
	Rule *cur = nullptr;
	auto fail = [&](const std::string &msg) {
		if (error && error->empty())
			*error = "line " + std::to_string(lineNo) + ": " + msg;
	};
	while (std::getline(in, raw)) {
		++lineNo;
		// Regexes may contain '#' or ';': only strip comments elsewhere.
		std::string line = trim(raw);
		const bool isRegex = lower(line).rfind("regex", 0) == 0;
		if (!isRegex)
			line = trim(stripComment(line));
		if (line.empty())
			continue;
		if (line.front() == '[') {
			const auto close = line.find(']');
			if (close == std::string::npos) {
				fail("missing ']'");
				continue;
			}
			set.rules_.emplace_back();
			cur = &set.rules_.back();
			cur->category = trim(line.substr(1, close - 1));
			continue;
		}
		const auto eq = line.find('=');
		if (eq == std::string::npos) {
			fail("expected key = value");
			continue;
		}
		if (!cur) {
			set.rules_.emplace_back();
			cur = &set.rules_.back();
		}
		const std::string key = lower(trim(line.substr(0, eq)));
		const std::string value = trim(line.substr(eq + 1));
		const std::string lv = lower(value);
		if (key == "action") {
			if (lv == "review" || lv == "flag")
				cur->action = FlagAction::Review;
			else if (lv == "cut")
				cur->action = FlagAction::Cut;
			else if (lv == "mute")
				cur->action = FlagAction::Mute;
			else if (lv == "bleep")
				cur->action = FlagAction::Bleep;
			else
				fail("unknown action '" + value + "'");
		} else if (key == "deadline") {
			if (lv == "cut")
				cur->deadline = GatePolicy::Cut;
			else if (lv == "mute")
				cur->deadline = GatePolicy::Mute;
			else if (lv == "hold")
				cur->deadline = GatePolicy::Hold;
			else if (lv == "allow")
				cur->deadline = GatePolicy::Allow;
			else
				fail("unknown deadline policy '" + value + "'");
		} else if (key == "pad_ms" || key == "pad_before_ms" || key == "pad_after_ms") {
			try {
				const Micros v = static_cast<Micros>(std::stoll(value)) * kMillisecond;
				if (key != "pad_after_ms")
					cur->padBefore = v;
				if (key != "pad_before_ms")
					cur->padAfter = v;
			} catch (...) {
				fail("bad number '" + value + "'");
			}
		} else if (key == "min_confidence") {
			try {
				cur->minConfidence = std::stof(value);
			} catch (...) {
				fail("bad number '" + value + "'");
			}
		} else if (key == "words") {
			for (const std::string &t : splitList(value)) {
				std::vector<std::string> phrase;
				std::istringstream ws(t);
				std::string w;
				while (ws >> w) {
					w = normalise(w);
					if (!w.empty())
						phrase.push_back(w);
				}
				if (!phrase.empty())
					cur->terms.push_back(std::move(phrase));
			}
		} else if (key == "regex") {
			try {
				cur->patterns.emplace_back(value, std::regex::ECMAScript | std::regex::icase);
				cur->patternText.push_back(value);
			} catch (const std::regex_error &) {
				fail("invalid regex '" + value + "'");
			}
		} else {
			fail("unknown key '" + key + "'");
		}
	}
	set.rules_.erase(std::remove_if(set.rules_.begin(), set.rules_.end(),
					[](const Rule &r) { return r.terms.empty() && r.patterns.empty(); }),
			 set.rules_.end());
	return set;
}

std::vector<Flag> RuleSet::match(const std::vector<Word> &words) const
{
	std::vector<std::string> norm;
	norm.reserve(words.size());
	for (const Word &w : words)
		norm.push_back(normalise(w.text));

	std::vector<Flag> out;
	for (const Rule &r : rules_) {
		std::vector<Flag> hits;
		auto hit = [&](std::size_t first, std::size_t last) {
			float conf = 1.0f;
			std::string label;
			for (std::size_t k = first; k <= last; ++k) {
				conf = std::min(conf, words[k].confidence);
				if (!label.empty())
					label += ' ';
				label += words[k].text;
			}
			if (conf < r.minConfidence)
				return;
			Flag f;
			f.range = {words[first].start - r.padBefore, words[last].end + r.padAfter};
			f.action = r.action;
			f.deadlinePolicy = r.deadline;
			f.source = "keyword:" + r.category;
			f.label = label;
			f.confidence = conf;
			hits.push_back(std::move(f));
		};
		for (std::size_t i = 0; i < words.size(); ++i) {
			if (norm[i].empty())
				continue;
			bool matched = false;
			for (const auto &term : r.terms) {
				if (i + term.size() > words.size())
					continue;
				bool all = true;
				for (std::size_t k = 0; k < term.size() && all; ++k)
					all = termMatches(term[k], norm[i + k]);
				if (all) {
					hit(i, i + term.size() - 1);
					matched = true;
					break;
				}
			}
			if (matched)
				continue;
			for (const std::regex &re : r.patterns)
				if (std::regex_search(norm[i], re)) {
					hit(i, i);
					break;
				}
		}
		// Merge overlapping hits of this rule into one flag.
		std::sort(hits.begin(), hits.end(), [](const Flag &a, const Flag &b) { return a.range.start < b.range.start; });
		for (Flag &f : hits) {
			if (!out.empty() && out.back().source == f.source && f.range.start <= out.back().range.end) {
				Flag &prev = out.back();
				prev.range.end = std::max(prev.range.end, f.range.end);
				prev.label += ", " + f.label;
				prev.confidence = std::min(prev.confidence, f.confidence);
				continue;
			}
			out.push_back(std::move(f));
		}
	}
	return out;
}

} // namespace sg
