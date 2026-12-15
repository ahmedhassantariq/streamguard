// The custom OBS output. It receives already-encoded packets from OBS (so the
// regular encoders do the heavy lifting), runs them through the DelayEngine,
// and a sender thread muxes whatever the scheduler releases to RTMP.

#include "controller.hpp"
#include "ffmpeg-sink.hpp"

#include <obs-module.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace sg {
namespace {

constexpr auto kPollInterval = std::chrono::milliseconds(2);
constexpr auto kReconnectDelay = std::chrono::seconds(2);
constexpr auto kReconnectGiveUp = std::chrono::seconds(60);

struct StreamGuardOutput {
	obs_output_t *output = nullptr;
	std::thread sender;
	std::atomic<bool> running{false};
	std::atomic<bool> encodeError{false};
	std::mutex waitMu;
	std::condition_variable waitCv;
	FfmpegSink sink;
	std::string url;
	VideoParams video;
	AudioParams audio;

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

void senderLoop(StreamGuardOutput *s)
{
	std::string err;
	auto &engine = Controller::instance().engine();

	auto connect = [&]() {
		s->sink.clearAbort();
		if (s->sink.open(s->url, s->video, s->audio, err))
			return true;
		blog(LOG_WARNING, "[StreamGuard] %s", err.c_str());
		return false;
	};

	if (!connect()) {
		s->running = false;
		obs_output_signal_stop(s->output, OBS_OUTPUT_CONNECT_FAILED);
		return;
	}
	blog(LOG_INFO, "[StreamGuard] connected; broadcasting with a %lld s delay",
	     static_cast<long long>(engine.config().delay / kSecond));
	obs_output_begin_data_capture(s->output, 0);

	using clock = std::chrono::steady_clock;
	clock::time_point lostAt{};
	clock::time_point nextAttempt{};

	while (s->running) {
		if (s->encodeError) {
			s->running = false;
			obs_output_signal_stop(s->output, OBS_OUTPUT_ENCODE_ERROR);
			break;
		}

		// The schedule keeps advancing even while disconnected, so the
		// delay and the moderation guarantees stay intact: packets due
		// during an outage are discarded, never sent unreviewed or late.
		for (const Packet &p : engine.poll()) {
			if (s->sink.isOpen() && !s->sink.write(p)) {
				blog(LOG_WARNING, "[StreamGuard] send failed, reconnecting");
				s->sink.close();
				lostAt = clock::now();
				nextAttempt = lostAt;
			}
		}

		if (!s->sink.isOpen()) {
			const auto now = clock::now();
			if (now - lostAt > kReconnectGiveUp) {
				s->running = false;
				obs_output_signal_stop(s->output, OBS_OUTPUT_DISCONNECTED);
				break;
			}
			if (now >= nextAttempt) {
				if (connect())
					blog(LOG_INFO, "[StreamGuard] reconnected");
				else
					nextAttempt = clock::now() + kReconnectDelay;
			}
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
	s->sink.abort();
	s->waitCv.notify_all();
	if (s->sender.joinable())
		s->sender.join();
	s->sink.close();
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
	s->url = obs_data_get_string(settings, "url");
	obs_data_release(settings);
	if (s->url.empty()) {
		obs_output_set_last_error(s->output, "No stream URL configured");
		return false;
	}

	uint8_t *extra = nullptr;
	size_t extraSize = 0;
	s->video = {};
	s->video.width = static_cast<int>(obs_encoder_get_width(venc));
	s->video.height = static_cast<int>(obs_encoder_get_height(venc));
	if (obs_encoder_get_extra_data(venc, &extra, &extraSize) && extra)
		s->video.extradata.assign(extra, extra + extraSize);

	s->audio = {};
	s->audio.sampleRate = static_cast<int>(obs_encoder_get_sample_rate(aenc));
	s->audio.channels = static_cast<int>(audio_output_get_channels(obs_get_audio()));
	if (obs_encoder_get_extra_data(aenc, &extra, &extraSize) && extra)
		s->audio.extradata.assign(extra, extra + extraSize);

	Controller::instance().engine().reset();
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
	Controller::instance().engine().push(std::move(p));
}

uint64_t totalBytes(void *data)
{
	return static_cast<StreamGuardOutput *>(data)->sink.bytesWritten();
}

} // namespace

void registerStreamGuardOutput()
{
	obs_output_info info = {};
	info.id = "streamguard_output";
	info.flags = OBS_OUTPUT_AV | OBS_OUTPUT_ENCODED;
	info.encoded_video_codecs = "h264";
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
