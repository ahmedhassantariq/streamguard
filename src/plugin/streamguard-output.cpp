// The custom OBS output. It receives already-encoded packets from OBS (so the
// regular encoders do the heavy lifting), runs them through the DelayEngine,
// and a sender thread muxes whatever the scheduler releases to RTMP.

#include "controller.hpp"
#include "ffmpeg-sink.hpp"

#include <obs-module.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

namespace sg {
namespace {

constexpr auto kPollInterval = std::chrono::milliseconds(2);

struct StreamGuardOutput {
	obs_output_t *output = nullptr;
	std::thread sender;
	std::atomic<bool> running{false};
	std::atomic<bool> encodeError{false};
	std::mutex waitMu;
	std::condition_variable waitCv;
	SteadyClock clock;
	std::unique_ptr<OutputPump> pump;
	std::vector<std::string> urls;
	StreamMedia media;

	bool sleepFor(std::chrono::milliseconds d)
	{
		std::unique_lock lk(waitMu);
		return !waitCv.wait_for(lk, d, [this] { return !running.load(); });
	}
};

Micros toMicros(int64_t v, uint32_t num, uint32_t den)
{
	if (den == 0)
		return 0;
	// v * num / den seconds; split to avoid overflow on very long streams.
	const int64_t scaled = v * static_cast<int64_t>(num);
	return (scaled / den) * kSecond + ((scaled % den) * kSecond) / den;
}

std::string redact(const std::string &url)
{
	// Never log stream keys: keep scheme://host only.
	const auto scheme = url.find("://");
	const auto slash = url.find('/', scheme == std::string::npos ? 0 : scheme + 3);
	return slash == std::string::npos ? url : url.substr(0, slash) + "/...";
}

void senderLoop(StreamGuardOutput *s)
{
	Controller &ctl = Controller::instance();
	std::string err;
	// A destination that isn't reachable yet is retried every 2 s, exactly
	// like one that dropped: the delay buffer fills meanwhile, and the
	// output only gives up once every destination has failed for 60 s.
	if (!s->pump->start(err))
		blog(LOG_WARNING, "[StreamGuard] no destination reachable yet, retrying: %s", err.c_str());
	else if (!err.empty())
		blog(LOG_WARNING, "[StreamGuard] not every destination connected: %s", err.c_str());
	blog(LOG_INFO, "[StreamGuard] live with a %lld s delay to %zu destination(s)",
	     static_cast<long long>(ctl.engine().config().delay / kSecond), s->urls.size());
	obs_output_begin_data_capture(s->output, 0);

	bool overflowReported = false;
	while (s->running) {
		if (s->encodeError) {
			s->running = false;
			obs_output_signal_stop(s->output, OBS_OUTPUT_ENCODE_ERROR);
			break;
		}
		// The schedule keeps advancing even while a destination is down, so
		// the delay and the moderation guarantees stay intact: packets due
		// during an outage are discarded, never sent unreviewed or late.
		if (s->pump->step() == OutputPump::State::Failed) {
			const auto st = s->pump->status();
			if (!st.empty() && !st.front().lastError.empty())
				obs_output_set_last_error(s->output, st.front().lastError.c_str());
			s->running = false;
			obs_output_signal_stop(s->output, OBS_OUTPUT_DISCONNECTED);
			break;
		}
		const EngineSnapshot snap = ctl.engine().snapshot();
		if (snap.overflowed && !overflowReported) {
			overflowReported = true;
			if (ctl.engine().config().overflow == OverflowPolicy::StopOutput) {
				obs_output_set_last_error(s->output, obs_module_text("StreamGuard.Error.Overflow"));
				s->running = false;
				obs_output_signal_stop(s->output, OBS_OUTPUT_ERROR);
				break;
			}
			blog(LOG_WARNING, "[StreamGuard] buffer full: discarding the oldest content");
		}
		if (!s->sleepFor(std::chrono::duration_cast<std::chrono::milliseconds>(kPollInterval)))
			break;
	}
}

const char *getName(void *)
{
	return obs_module_text("StreamGuard.Output");
}

void *create(obs_data_t *, obs_output_t *output)
{
	auto *s = new StreamGuardOutput;
	s->output = output;
	return s;
}

void joinSender(StreamGuardOutput *s)
{
	s->running = false;
	if (s->pump)
		s->pump->abortAll();
	s->waitCv.notify_all();
	if (s->sender.joinable())
		s->sender.join();
	Controller::instance().setPump(nullptr);
	if (s->pump)
		s->pump->stop();
	s->pump.reset();
}

void destroy(void *data)
{
	auto *s = static_cast<StreamGuardOutput *>(data);
	joinSender(s);
	delete s;
}

bool start(void *data)
{
	auto *s = static_cast<StreamGuardOutput *>(data);
	joinSender(s); // in case a previous run ended via signal_stop

	if (!obs_output_can_begin_data_capture(s->output, 0))
		return false;
	if (!obs_output_initialize_encoders(s->output, 0))
		return false;

	obs_encoder_t *venc = obs_output_get_video_encoder(s->output);
	obs_encoder_t *aenc = obs_output_get_audio_encoder(s->output, 0);
	if (!venc || !aenc)
		return false;

	obs_data_t *settings = obs_output_get_settings(s->output);
	s->urls.clear();
	if (const char *u = obs_data_get_string(settings, "url"); u && *u)
		s->urls.push_back(u);
	obs_data_array_t *extra = obs_data_get_array(settings, "extra");
	for (size_t i = 0; extra && i < obs_data_array_count(extra); ++i) {
		obs_data_t *item = obs_data_array_item(extra, i);
		if (const char *u = obs_data_get_string(item, "url"); u && *u)
			s->urls.push_back(u);
		obs_data_release(item);
	}
	obs_data_array_release(extra);
	obs_data_release(settings);
	if (s->urls.empty()) {
		obs_output_set_last_error(s->output, "No stream URL configured");
		return false;
	}

	uint8_t *extraData = nullptr;
	size_t extraSize = 0;
	StreamMedia &m = s->media;
	m = {};
	const char *codec = obs_encoder_get_codec(venc);
	m.video.codec = codec ? codec : "h264";
	m.video.width = static_cast<int>(obs_encoder_get_width(venc));
	m.video.height = static_cast<int>(obs_encoder_get_height(venc));
	if (obs_encoder_get_extra_data(venc, &extraData, &extraSize) && extraData)
		m.video.extradata.assign(extraData, extraData + extraSize);
	m.audio.sampleRate = static_cast<int>(obs_encoder_get_sample_rate(aenc));
	m.audio.channels = static_cast<int>(audio_output_get_channels(obs_get_audio()));
	if (obs_encoder_get_extra_data(aenc, &extraData, &extraSize) && extraData)
		m.audio.extradata.assign(extraData, extraData + extraSize);

	Controller &ctl = Controller::instance();
	ctl.streamStarting(m);
	s->pump = std::make_unique<OutputPump>(ctl.engine(), s->clock);
	for (size_t i = 0; i < s->urls.size(); ++i) {
		const std::string label = (i == 0 ? std::string("main ") : "extra " + std::to_string(i) + " ") +
					  redact(s->urls[i]);
		s->pump->addSink(std::make_unique<FfmpegSink>(label, s->urls[i], m.video, m.audio));
	}
	ctl.setPump(s->pump.get());
	s->encodeError = false;
	s->running = true;
	s->sender = std::thread(senderLoop, s);
	return true;
}

void stop(void *data, uint64_t)
{
	auto *s = static_cast<StreamGuardOutput *>(data);
	// Stop immediately: content still in the delay buffer is discarded,
	// which is the safe choice for a moderation tool.
	obs_output_end_data_capture(s->output);
	joinSender(s);
	Controller::instance().streamStopped();
}

void encodedPacket(void *data, struct encoder_packet *pkt)
{
	auto *s = static_cast<StreamGuardOutput *>(data);
	if (!pkt) { // OBS signals encoder failure with a null packet
		s->encodeError = true;
		return;
	}
	Packet p;
	p.type = pkt->type == OBS_ENCODER_VIDEO ? TrackType::Video : TrackType::Audio;
	p.track = static_cast<int>(pkt->track_idx);
	p.pts = toMicros(pkt->pts, static_cast<uint32_t>(pkt->timebase_num), static_cast<uint32_t>(pkt->timebase_den));
	p.dts = toMicros(pkt->dts, static_cast<uint32_t>(pkt->timebase_num), static_cast<uint32_t>(pkt->timebase_den));
	p.keyframe = pkt->keyframe;
	p.priority = pkt->priority;
	p.data = std::make_shared<const std::vector<uint8_t>>(pkt->data, pkt->data + pkt->size);
	Controller &ctl = Controller::instance();
	if (!p.isVideo())
		ctl.onAudioPacket(p); // speech recognition (copies the shared payload)
	ctl.engine().push(std::move(p));
}

uint64_t totalBytes(void *data)
{
	auto *s = static_cast<StreamGuardOutput *>(data);
	return s->pump ? s->pump->bytesWritten() : 0;
}

} // namespace

void registerStreamGuardOutput()
{
	obs_output_info info = {};
	info.id = "streamguard_output";
	info.flags = OBS_OUTPUT_AV | OBS_OUTPUT_ENCODED;
	info.encoded_video_codecs = "h264;hevc;av1"; // HEVC/AV1 via enhanced FLV
	info.encoded_audio_codecs = "aac";
	info.get_name = getName;
	info.create = create;
	info.destroy = destroy;
	info.start = start;
	info.stop = stop;
	info.encoded_packet = encodedPacket;
	info.get_total_bytes = totalBytes;
	obs_register_output(&info);
}

} // namespace sg
