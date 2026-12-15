#include "model-downloader.hpp"

#include <curl/curl.h>

#include <QCryptographicHash>
#include <QFile>

#include <cstdio>
#include <filesystem>

namespace sg {

namespace {

// whisper.cpp's official models (sizes and SHA-1 from its models/README.md,
// v1.9.6). Recognition runs on the CPU in this build: a pass over 5 s of audio
// every 2 s must keep up, which the models up to "small" do on typical PCs.
const std::vector<SpeechModel> kModels = {
	{"tiny", "All languages - fastest, least accurate", "75 MB", "bd577a113a864445d4c299885e0cb97d4ba92b5f", false},
	{"tiny.en", "English only - fastest, least accurate", "75 MB", "c78c86eb1a8faa21b369bcd33207cc90d64ae9df", true},
	{"base", "All languages - fast, good for clear speech", "142 MB", "465707469ff3a37a2b9b8d8f89f2f99de7299dac", false},
	{"base.en", "English only - fast, good for clear speech", "142 MB", "137c40403d78fd54d454da0f9bd998f78703390c", true},
	{"small", "All languages - more accurate, needs a faster CPU", "466 MB", "55356645c2b361a969dfd0ef2c5a50d530afd8d5", false},
	{"small.en", "English only - more accurate, needs a faster CPU", "466 MB", "db8a495a91d927739e50b3fc1cc4c6b8f6c2d022", true},
	{"medium", "All languages - accurate, may not keep up live on a CPU", "1.5 GB", "fd9727b6e1217c2f614f9b698455c4ffd82463b4", false},
	{"medium.en", "English only - accurate, may not keep up live on a CPU", "1.5 GB", "8c30f0e44ce9560643ebd10bbe50cd20eafd3723", true},
	{"large-v3-turbo-q5_0", "All languages - most accurate, too slow for live use on most CPUs", "547 MB", "e050f7970618a659205450ad97eb95a18d69c9ee", false},
};

// OBS hands out UTF-8 paths; std::filesystem needs to be told so on Windows.
std::filesystem::path u8(const std::string &s)
{
	return std::filesystem::path(std::u8string(s.begin(), s.end()));
}

size_t onData(char *ptr, size_t size, size_t n, void *user)
{
	return std::fwrite(ptr, size, n, static_cast<std::FILE *>(user)) * size;
}

} // namespace

const std::vector<SpeechModel> &speechModels()
{
	return kModels;
}

const SpeechModel *findSpeechModel(const std::string &id)
{
	for (const SpeechModel &m : kModels)
		if (id == m.id)
			return &m;
	return nullptr;
}

std::string speechModelFile(const SpeechModel &m)
{
	return std::string("ggml-") + m.id + ".bin";
}

std::string speechModelUrl(const SpeechModel &m)
{
	return "https://huggingface.co/ggerganov/whisper.cpp/resolve/main/" + speechModelFile(m);
}

const SpeechModel *speechModelForPath(const std::string &path)
{
	const std::string name = std::filesystem::path(std::u8string(path.begin(), path.end())).filename().string();
	for (const SpeechModel &m : kModels)
		if (name == speechModelFile(m))
			return &m;
	return nullptr;
}

ModelDownloader::~ModelDownloader()
{
	cancel();
	wait();
}

void ModelDownloader::start(const std::string &url, const std::string &destination, const std::string &sha1)
{
	cancel();
	wait();
	cancel_ = false;
	received_ = 0;
	total_ = 0;
	{
		std::lock_guard lk(mu_);
		error_.clear();
		destination_ = destination;
	}
	state_ = State::Downloading;
	thread_ = std::thread(&ModelDownloader::run, this, url, destination, sha1);
}

void ModelDownloader::cancel()
{
	cancel_ = true;
}

void ModelDownloader::wait()
{
	if (thread_.joinable())
		thread_.join();
}

std::string ModelDownloader::error() const
{
	std::lock_guard lk(mu_);
	return error_;
}

std::string ModelDownloader::destination() const
{
	std::lock_guard lk(mu_);
	return destination_;
}

void ModelDownloader::run(std::string url, std::string dest, std::string sha1)
{
	auto fail = [this](const std::string &why, State st = State::Failed) {
		std::lock_guard lk(mu_);
		error_ = why;
		state_ = st;
	};
	namespace fs = std::filesystem;
	std::error_code ec;
	fs::create_directories(u8(dest).parent_path(), ec);
	const std::string part = dest + ".part";
#ifdef _WIN32
	std::FILE *f = _wfopen(u8(part).c_str(), L"wb");
#else
	std::FILE *f = std::fopen(part.c_str(), "wb");
#endif
	if (!f)
		return fail("can't write " + part);

	CURL *curl = curl_easy_init();
	if (!curl) {
		std::fclose(f);
		return fail("can't start the download");
	}
	char err[CURL_ERROR_SIZE] = {};
	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
	curl_easy_setopt(curl, CURLOPT_USERAGENT, "StreamGuard-OBS-plugin");
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, onData);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, f);
	curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, err);
	curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(curl, CURLOPT_XFERINFODATA, this);
	curl_easy_setopt(
		curl, CURLOPT_XFERINFOFUNCTION,
		+[](void *user, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) -> int {
			auto *self = static_cast<ModelDownloader *>(user);
			self->total_ = static_cast<std::uint64_t>(dltotal);
			self->received_ = static_cast<std::uint64_t>(dlnow);
			return self->cancel_ ? 1 : 0; // non-zero aborts the transfer
		});
	// Windows' certificate store (Schannel) validates the server.
	curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS, static_cast<long>(CURLSSLOPT_NATIVE_CA));
	const CURLcode rc = curl_easy_perform(curl);
	curl_easy_cleanup(curl);
	std::fclose(f);

	if (cancel_) {
		fs::remove(u8(part), ec);
		return fail("cancelled", State::Cancelled);
	}
	if (rc != CURLE_OK) {
		fs::remove(u8(part), ec);
		return fail(err[0] ? err : curl_easy_strerror(rc));
	}

	state_ = State::Verifying;
	QFile file(QString::fromUtf8(part.c_str()));
	QCryptographicHash hash(QCryptographicHash::Sha1);
	if (!file.open(QIODevice::ReadOnly) || !hash.addData(&file)) {
		fs::remove(u8(part), ec);
		return fail("can't read the downloaded file");
	}
	file.close();
	const std::string got = hash.result().toHex().toStdString();
	if (!sha1.empty() && got != sha1) {
		fs::remove(u8(part), ec);
		return fail("the download is damaged (checksum mismatch); try again");
	}
	fs::remove(u8(dest), ec);
	fs::rename(u8(part), u8(dest), ec);
	if (ec)
		return fail("can't save " + dest + ": " + ec.message());
	state_ = State::Done;
}

} // namespace sg
