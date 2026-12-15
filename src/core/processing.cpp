#include "processing.hpp"

#include <algorithm>
#include <map>

namespace sg {

std::string validateReplacement(const ProcessingJob &job, const std::vector<Packet> &out)
{
	std::map<std::pair<int, int>, Micros> lastDts; // (type, track) -> dts
	bool sawVideo = false;
	for (const Packet &p : out) {
		if (!maskHas(job.tracks, p.type))
			return "packet on a track the edit does not cover";
		if (!p.data)
			return "packet without payload";
		if (p.isVideo()) {
			if (p.dts < job.start.dts || p.dts >= job.end.dts)
				return "video dts outside the edit range";
			if (p.pts < job.start.pts || p.pts >= job.end.pts)
				return "video pts outside the edit range";
			if (p.dts > p.pts)
				return "video dts after pts";
			if (!sawVideo && !(p.keyframe && p.pts == job.start.pts && p.dts == job.start.dts))
				return "replacement video must start with a keyframe at the range start";
			sawVideo = true;
		} else if (p.pts < job.start.pts || p.pts >= job.end.pts) {
			return "audio pts outside the edit range";
		}
		const auto key = std::make_pair(static_cast<int>(p.type), p.track);
		auto it = lastDts.find(key);
		if (it != lastDts.end() && p.dts <= it->second)
			return "decode timestamps must strictly increase";
		lastDts[key] = p.dts;
	}
	if (maskHas(job.tracks, TrackType::Video) && !sawVideo)
		return "no replacement video";
	return {};
}

std::vector<Packet> processFreeze(const ProcessingJob &job)
{
	std::vector<Packet> out;
	std::optional<Packet> still = job.previousKeyframe;
	if (!still) {
		for (const Packet &p : job.packets)
			if (p.isVideo() && p.keyframe) {
				still = p;
				break;
			}
	}
	// Every copy is an intra frame, which decoders output in decode order:
	// hand out the range's presentation times in ascending order so the
	// frozen frames are also presented in order (B-frame streams).
	std::vector<Micros> pts;
	for (const Packet &p : job.packets)
		if (p.isVideo())
			pts.push_back(p.pts);
	std::sort(pts.begin(), pts.end());
	std::size_t i = 0;
	for (const Packet &p : job.packets) {
		if (!p.isVideo()) {
			if (maskHas(job.tracks, TrackType::Audio))
				out.push_back(p); // freeze leaves sound alone
			continue;
		}
		Packet q = p;
		if (still)
			q.data = still->data;
		q.pts = std::max(pts[i++], p.dts);
		// Only the first frame is flagged: the keyframe index stays as it was.
		q.keyframe = p.pts == job.start.pts && p.dts == job.start.dts;
		out.push_back(std::move(q));
	}
	return out;
}

std::vector<Packet> processSilence(const ProcessingJob &job,
				   const std::shared_ptr<const std::vector<std::uint8_t>> &silentFrame)
{
	std::vector<Packet> out;
	for (const Packet &p : job.packets) {
		Packet q = p;
		if (!p.isVideo() && silentFrame)
			q.data = silentFrame;
		out.push_back(std::move(q));
	}
	return out;
}

std::vector<Packet> makeFreezeFiller(const FillerRequest &req)
{
	std::vector<Packet> out;
	if (req.duration <= 0)
		return out;
	if (req.lastKeyframe && req.lastKeyframe->data) {
		const Micros step = req.frameInterval > 0 ? req.frameInterval : 33'333;
		// Leave at least one frame interval before the live stream resumes,
		// so no two frames share a slot at constant frame rate.
		for (Micros t = 0; t == 0 || t + step <= req.duration; t += step) {
			Packet p = *req.lastKeyframe;
			p.dts = t;
			p.pts = t + req.reorderDelay;
			p.keyframe = true;
			out.push_back(std::move(p));
		}
	}
	if (req.silentAudioFrame && req.audioFrameDuration > 0) {
		for (Micros t = 0; t < req.duration; t += req.audioFrameDuration) {
			Packet p;
			p.type = TrackType::Audio;
			p.track = req.audioTrack;
			p.pts = p.dts = t;
			p.keyframe = true;
			p.data = req.silentAudioFrame;
			out.push_back(std::move(p));
		}
	}
	return out;
}

} // namespace sg
