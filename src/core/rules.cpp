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

// UTF-8 -> code points (invalid bytes are skipped).
std::vector<char32_t> decodeUtf8(const std::string &s)
{
	std::vector<char32_t> out;
	for (std::size_t i = 0; i < s.size();) {
		const auto c = static_cast<unsigned char>(s[i]);
		int n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
		if (n == 0 || i + static_cast<std::size_t>(n) > s.size()) {
			++i;
			continue;
		}
		char32_t cp = n == 1 ? c : c & (0x7F >> n);
		for (int k = 1; k < n; ++k)
			cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
		out.push_back(cp);
		i += static_cast<std::size_t>(n);
	}
	return out;
}

// Devanagari consonant -> sound class (0 = ignore).
char devanagariClass(char32_t c)
{
	switch (c) {
	case 0x0915: case 0x0916: case 0x0917: case 0x0918: case 0x0958: case 0x0959: case 0x095A: return 'K';
	case 0x0919: case 0x091E: case 0x0923: case 0x0928: case 0x0902: case 0x0901: return 'N';
	case 0x091A: case 0x091B: return 'C';
	case 0x091C: case 0x091D: case 0x095B: return 'J';
	case 0x091F: case 0x0920: case 0x0921: case 0x0922: case 0x0924: case 0x0925: case 0x0926: case 0x0927:
	case 0x095C: case 0x095D: return 'T';
	case 0x092A: case 0x092B: case 0x092C: case 0x092D: case 0x092E: case 0x095E: return 'P';
	case 0x092F: case 0x095F: return 'Y';
	case 0x0930: case 0x0932: case 0x0933: return 'R';
	case 0x0935: return 'W';
	case 0x0936: case 0x0937: case 0x0938: return 'S';
	default: return 0;
	}
}

// Devanagari vowel sign or independent vowel -> coarse vowel class.
char devanagariVowel(char32_t c)
{
	switch (c) {
	case 0x093E: case 0x0905: case 0x0906: return 'a';
	case 0x093F: case 0x0940: case 0x0947: case 0x0948: case 0x0907: case 0x0908: case 0x090F: case 0x0910:
		return 'i';
	case 0x0941: case 0x0942: case 0x094B: case 0x094C: case 0x0909: case 0x090A: case 0x0913: case 0x0914:
		return 'u';
	default: return 0;
	}
}

// Sound skeleton of consecutive words: their keys run together, inner
// vowels dropped and only the last word's final vowel kept, so a phrase
// matches whether the recogniser splits or merges its words.
std::string skeleton(const std::vector<std::string> &keys, std::size_t from, std::size_t to)
{
	std::string s;
	for (std::size_t i = from; i < to; ++i)
		for (char c : keys[i])
			if (std::isupper(static_cast<unsigned char>(c)) && (s.empty() || s.back() != c))
				s += c;
	if (to > from && !keys[to - 1].empty() && std::islower(static_cast<unsigned char>(keys[to - 1].back())))
		s += keys[to - 1].back();
	return s;
}

// Sounds-like keys need some substance: "harami" (RPi) yes, "ram" (RP) no.
constexpr std::size_t kMinSoundsLike = 3;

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
	for (std::size_t i = 0; i < word.size(); ++i) {
		const auto u = static_cast<unsigned char>(word[i]);
		if (u < 0x80) {
			if (std::isalnum(u) || u == '\'' || u == '*')
				out += static_cast<char>(std::tolower(u));
			continue;
		}
		// Drop non-ASCII punctuation that sticks to words: Devanagari danda
		// (U+0964/0965), zero-width joiners and general punctuation
		// (U+2000-U+206F: dashes, quotes, ellipsis).
		std::size_t n = (u >> 5) == 6 ? 2 : (u >> 4) == 14 ? 3 : (u >> 3) == 30 ? 4 : 1;
		const std::string ch = word.substr(i, n);
		const auto cps = decodeUtf8(ch);
		const char32_t cp = cps.empty() ? 0 : cps.front();
		if (!(cp == 0x0964 || cp == 0x0965 || (cp >= 0x2000 && cp <= 0x206F)))
			out += ch;
		i += n - 1;
	}
	return out;
}

std::string RuleSet::phoneticKey(const std::string &word)
{
	const auto cps = decodeUtf8(normalise(word));
	std::string key;
	char vowel = 0; // vowel since the last consonant (only the final one counts)
	auto consonant = [&](char cls) {
		if (key.empty() || key.back() != cls)
			key += cls;
		vowel = 0;
	};
	for (std::size_t i = 0; i < cps.size(); ++i) {
		const char32_t c = cps[i];
		const char32_t next = i + 1 < cps.size() ? cps[i + 1] : 0;
		if (c < 0x80) {
			switch (static_cast<char>(c)) {
			case 'k': case 'g': case 'q': consonant('K'); break;
			case 'c': consonant('C'); break; // ch, chh: the h is dropped below
			case 'j': case 'z': consonant('J'); break;
			case 't': case 'd': consonant('T'); break;
			case 'n': consonant('N'); break;
			case 'p': case 'b': case 'f': case 'm': consonant('P'); break;
			case 'r': case 'l': consonant('R'); break;
			case 'v': case 'w': consonant('W'); break;
			case 's': consonant('S'); break;
			case 'x': consonant('K'); consonant('S'); break;
			case 'y':
				if (next == 0)
					vowel = 'i'; // "kaminey"
				else
					consonant('Y');
				break;
			case 'a': vowel = 'a'; break;
			case 'e': case 'i': vowel = 'i'; break;
			case 'o': case 'u': vowel = 'u'; break;
			default: break; // h, digits, apostrophes
			}
			continue;
		}
		if (const char cls = devanagariClass(c)) {
			consonant(cls);
		} else if (const char v = devanagariVowel(c)) {
			vowel = v;
		}
		// virama, nukta, visarga, h (U+0939): nothing
	}
	if (vowel)
		key += vowel;
	return key;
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
		} else if (key == "match") {
			if (lv == "sounds-like" || lv == "soundslike" || lv == "fuzzy")
				cur->soundsLike = true;
			else if (lv == "exact")
				cur->soundsLike = false;
			else
				fail("unknown match mode '" + value + "' (exact or sounds-like)");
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
	for (Rule &r : set.rules_)
		for (const auto &term : r.terms) {
			std::vector<std::string> keys;
			for (const std::string &w : term)
				keys.push_back(phoneticKey(w));
			r.termKeys.push_back(std::move(keys));
		}
	return set;
}

void LiveMatcher::clear()
{
	context_.clear();
	raised_.clear();
}

std::vector<Flag> LiveMatcher::push(const RuleSet &rules, const std::vector<Word> &words)
{
	for (const Word &w : words) {
		// A word heard again at (nearly) the same moment: keep the newer
		// pass's version, which had more context around it.
		context_.erase(std::remove_if(context_.begin(), context_.end(),
					      [&w](const Word &c) {
						      // Same moment: starts within 250 ms and the two
						      // overlap (short neighbours like "ke" stay).
						      return std::llabs(c.start - w.start) < 250 * kMillisecond &&
							     c.start < std::max(w.end, w.start + 1) && w.start < std::max(c.end, c.start + 1);
					      }),
			       context_.end());
		context_.insert(std::upper_bound(context_.begin(), context_.end(), w,
						 [](const Word &a, const Word &b) { return a.start < b.start; }),
				w);
	}
	if (context_.empty())
		return {};
	const Micros newest = context_.back().end;
	context_.erase(std::remove_if(context_.begin(), context_.end(),
				      [&](const Word &c) { return c.end < newest - keep_; }),
		       context_.end());
	raised_.erase(std::remove_if(raised_.begin(), raised_.end(),
				     [&](const Flag &f) { return f.range.end < newest - 2 * keep_; }),
		      raised_.end());

	std::vector<Flag> out;
	for (Flag &f : rules.match(context_)) {
		const bool seen = std::any_of(raised_.begin(), raised_.end(), [&f](const Flag &r) {
			return r.source == f.source && r.range.start < f.range.end && f.range.start < r.range.end;
		});
		if (seen)
			continue;
		raised_.push_back(f);
		out.push_back(std::move(f));
	}
	return out;
}

std::vector<Flag> RuleSet::match(const std::vector<Word> &words) const
{
	std::vector<std::string> norm, keys;
	norm.reserve(words.size());
	for (const Word &w : words)
		norm.push_back(normalise(w.text));
	if (std::any_of(rules_.begin(), rules_.end(), [](const Rule &r) { return r.soundsLike; }))
		for (const std::string &n : norm)
			keys.push_back(phoneticKey(n));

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
			for (std::size_t t = 0; t < r.terms.size() && !matched; ++t) {
				const auto &term = r.terms[t];
				if (r.soundsLike) {
					const auto &tk = r.termKeys[t];
					const std::string want = skeleton(tk, 0, tk.size());
					const bool prefix = term.size() == 1 && !term[0].empty() && term[0].back() == '*';
					if (want.size() >= kMinSoundsLike) {
						if (prefix) {
							if (keys[i].compare(0, want.size(), want) == 0 && keys[i].size() >= want.size()) {
								hit(i, i);
								matched = true;
							}
							continue;
						}
						// Phrases: the recogniser may merge or split one word
						// (try one word fewer or more). Single words must
						// match one word: "kamina" must not match "kaam na".
						const std::size_t lo = term.size() > 1 ? term.size() - 1 : 1;
						const std::size_t hi = term.size() > 1 ? term.size() + 1 : 1;
						for (std::size_t j = i + lo; j <= std::min(words.size(), i + hi); ++j)
							if (skeleton(keys, i, j) == want) {
								hit(i, j - 1);
								matched = true;
								break;
							}
						continue;
					}
					// Too short to compare by sound: fall through to spelling.
				}
				if (i + term.size() > words.size())
					continue;
				bool all = true;
				for (std::size_t k = 0; k < term.size() && all; ++k)
					all = termMatches(term[k], norm[i + k]);
				if (all) {
					hit(i, i + term.size() - 1);
					matched = true;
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
