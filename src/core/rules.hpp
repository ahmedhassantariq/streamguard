// Keyword moderation rules: turn timed transcript words into flags.
#pragma once

#include "delay_engine.hpp"

#include <regex>
#include <string>
#include <vector>

namespace sg {

// One recognised word on the input timeline (from ASR or captions).
struct Word {
	std::string text;
	Micros start = 0;
	Micros end = 0;
	float confidence = 1.0f;
};

struct Rule {
	std::string category = "default";
	FlagAction action = FlagAction::Review;
	std::optional<GatePolicy> deadline;   // for Review
	Micros padBefore = 150 * kMillisecond;
	Micros padAfter = 150 * kMillisecond;
	float minConfidence = 0.0f;
	// Terms, normalised to lower case. A term is a word, a word ending in
	// '*' (prefix match), or several words (a phrase).
	std::vector<std::vector<std::string>> terms;
	std::vector<std::regex> patterns;     // matched against single words
	std::vector<std::string> patternText;
};

// A set of rules, written as INI-style sections:
//
//   [profanity]
//   action   = bleep        ; review | cut | mute | bleep
//   deadline = mute         ; review only: cut | mute | hold | allow
//   pad_ms   = 150          ; or pad_before_ms / pad_after_ms
//   min_confidence = 0.4
//   words    = darn, heck*, "oh no"
//   regex    = ^fr[i1]ck$
//
// '#' and ';' start comments. Lines in a section may repeat `words` and `regex`.
class RuleSet {
public:
	static RuleSet parse(const std::string &text, std::string *error = nullptr);

	const std::vector<Rule> &rules() const { return rules_; }
	bool empty() const { return rules_.empty(); }

	// Flags for every rule match. Overlapping matches of one rule merge.
	std::vector<Flag> match(const std::vector<Word> &words) const;

	// Lower case, letters/digits/apostrophes only (UTF-8 bytes >= 0x80 kept).
	static std::string normalise(const std::string &word);

private:
	std::vector<Rule> rules_;
};

} // namespace sg
