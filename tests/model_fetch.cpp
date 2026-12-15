// Downloads a speech model with the plugin's downloader and verifies it.
// Usage: streamguard_model_fetch [model-id] [folder]   (default: tiny.en .)
#include "plugin/model-downloader.hpp"

#include <chrono>
#include <cstdio>
#include <thread>

int main(int argc, char **argv)
{
	const std::string id = argc > 1 ? argv[1] : "tiny.en";
	const std::string dir = argc > 2 ? argv[2] : ".";
	const sg::SpeechModel *m = sg::findSpeechModel(id);
	if (!m) {
		std::fprintf(stderr, "unknown model %s\n", id.c_str());
		return 2;
	}
	sg::ModelDownloader d;
	const std::string dest = dir + "/" + sg::speechModelFile(*m);
	d.start(sg::speechModelUrl(*m), dest, m->sha1);
	using S = sg::ModelDownloader::State;
	while (d.state() == S::Downloading || d.state() == S::Verifying) {
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		std::printf("\r%s %6.1f / %6.1f MB", d.state() == S::Verifying ? "verifying " : "downloading",
			    d.received() / 1048576.0, d.total() / 1048576.0);
		std::fflush(stdout);
	}
	d.wait();
	std::printf("\n%s %s\n", d.state() == S::Done ? "OK" : "FAILED", d.error().c_str());
	return d.state() == S::Done ? 0 : 1;
}
