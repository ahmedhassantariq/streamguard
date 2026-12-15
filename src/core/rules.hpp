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
	// Speech recognisers place word starts late (whisper's DTW timings by
	// 100-200 ms), so the lead before a word is the larger pad by default:
	// a bleep must not let the first sound of the word through.
	Micros padBefore = 350 * kMillisecond;
	Micros padAfter = 200 * kMillisecond;
	float minConfidence = 0.0f;
	// match = sounds-like: compare words by phoneticKey() instead of spelling,
	// so speech-recognition misspellings and Roman vs Devanagari script match.
	bool soundsLike = false;
	// Terms, normalised to lower case. A term is a word, a word ending in
	// '*' (prefix match), or several words (a phrase).
	std::vector<std::vector<std::string>> terms;
	std::vector<std::vector<std::string>> termKeys; // phoneticKey of each term word
	std::vector<std::regex> patterns;     // matched against single words
	std::vector<std::string> patternText;
};

// A set of rules, written as INI-style sections:
//
//   [profanity]
//   action   = bleep        ; review | cut | mute | bleep
//   deadline = mute         ; review only: cut | mute | hold | allow
//   pad_before_ms = 350     ; default 350, pad_after_ms default 200 (pad_ms sets both)
//   min_confidence = 0.4
//   match    = sounds-like  ; or exact (default); see phoneticKey()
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

	// A rough "sounds like" key that is the same for Roman (Hinglish) and
	// Devanagari spellings of a word, and forgiving of the confusions speech
	// recognition makes: k/g, t/d (and retroflex), ch/chh, b/p/m, r/l, s/sh,
	// e/i, u/o, doubled letters, h. Inner vowels are dropped; the final vowel
	// is kept, coarsely (a | i/e | u/o), so "gandu" and "ganda" differ.
	// Examples: "kutte", "kutti", "कुत्ते", "गुटी" -> "KTi"; "bacche", "मच्छे" -> "PCi".
	static std::string phoneticKey(const std::string &word);

private:
	std::vector<Rule> rules_;
};

// Matches rules against a live transcript that arrives in pieces (one per
// recognition pass). Overlapping passes re-hear words, sometimes spelled
// differently, and a phrase can straddle two passes; so words go into a
// rolling transcript (a re-heard word replaces the earlier version at the
// same moment) and the rules run over all of it. Each match is reported once.
class LiveMatcher {
public:
	explicit LiveMatcher(Micros keep = 8 * kSecond) : keep_(keep) {}

	// Adds the words of one pass; returns the flags they complete.
	std::vector<Flag> push(const RuleSet &rules, const std::vector<Word> &words);
	void clear();

private:
	Micros keep_;
	std::vector<Word> context_;  // sorted by start
	std::vector<Flag> raised_;   // recent, to report each match once
};

} // namespace sg
