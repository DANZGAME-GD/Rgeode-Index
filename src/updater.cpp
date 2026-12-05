#include <Geode/Geode.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <Geode/utils/web.hpp>

using namespace geode::prelude;

#include <Geode/modify/MenuLayer.hpp>
class $modify(MenuLayerExt, MenuLayer) {
	bool init() {
		if (!MenuLayer::init()) return false;

		static int ok = 0;
		if (ok++) return true;

		static auto id = std::string(getMod()->getID());
		static auto repo = getMod()->getMetadata().getLinks().getSourceURL().value_or("https://github.com/DANZGAME-GD/Rgeode-Index");

		// Extract owner/repo from GitHub URL
		std::string ownerRepo = repo;
		{
			auto p = ownerRepo.find("github.com/");
			if (p != std::string::npos) ownerRepo = ownerRepo.substr(p + std::string("github.com/").size());
			if (!ownerRepo.empty() && ownerRepo.back() == '/') ownerRepo.pop_back();
			if (ownerRepo.size() > 5 && ownerRepo.substr(ownerRepo.size() - 4) == ".git") ownerRepo = ownerRepo.substr(0, ownerRepo.size() - 4);
		}

		auto apiUrl = fmt::format("https://api.github.com/repos/{}/releases/latest", ownerRepo);
		auto assetName = id + ".geode";

		auto webListener = new async::TaskHolder<web::WebResponse>;
		auto req = web::WebRequest();
		req.header("Accept", "application/vnd.github+json");
		req.header("User-Agent", "rgdps-index-updater");
		webListener->spawn(
			req.get(apiUrl),
			[_this = Ref(this), webListener, assetName](web::WebResponse res) {
				webListener->cancel();
				if (!res.ok()) return;

				auto body = res.string().unwrapOr("");
				if (body.empty()) return;

				// Find the asset block for our .geode
				std::string needle = "\"name\":\"" + assetName + "\"";
				auto pos = body.find(needle);
				if (pos == std::string::npos) {
					needle = "\"name\": \"" + assetName + "\"";
					pos = body.find(needle);
				}
				if (pos == std::string::npos) return;

				// Look around the asset entry for browser_download_url and size
				auto blockStart = body.rfind('{', pos);
				auto blockEnd = body.find('}', pos);
				if (blockStart == std::string::npos || blockEnd == std::string::npos || blockEnd <= blockStart) return;
				auto block = body.substr(blockStart, blockEnd - blockStart + 1);

				// parse "browser_download_url":"..."
				std::string downloadUrl;
				{
					std::string key = "\"browser_download_url\":\"";
					auto p = block.find(key);
					if (p == std::string::npos) { key = "\"browser_download_url\": \""; p = block.find(key); }
					if (p != std::string::npos) {
						p += key.size();
						auto e = block.find('"', p);
						if (e != std::string::npos) downloadUrl = block.substr(p, e - p);
					}
				}
				if (downloadUrl.empty()) return;

				// parse "size":12345
				size_t remoteSize = 0;
				{
					std::string key = "\"size\":";
					auto p = block.find(key);
					if (p != std::string::npos) {
						p += key.size();
						while (p < block.size() && (block[p] == ' ' || block[p] == '\t')) ++p;
						auto e = p;
						while (e < block.size() && block[e] >= '0' && block[e] <= '9') ++e;
						if (e > p) remoteSize = static_cast<size_t>(std::stoull(block.substr(p, e - p)));
					}
				}
				if (remoteSize == 0) return;

				auto err_code_to_ignore = std::error_code();
				auto installed_size = std::filesystem::file_size(getMod()->getPackagePath().string(), err_code_to_ignore);
				if (installed_size == remoteSize) return;

				openInfoPopup(id);

				auto pop = geode::createQuickPopup(
					(getMod()->getName() + " Update!").c_str(),
					fmt::format(
						"Latest release size mismatch with installed one!"
						"\n" "Download latest release of mod?"
					),
					"Later.", "Yes", [assetName, downloadUrl](CCNode* pop, bool Yes) {
						if (!Yes) return;

						Ref state_win = Notification::create("Downloading... (///%)");
						state_win->setTime(1337.f);
						state_win->show();

						auto dlReq = web::WebRequest();
						dlReq.onProgress([state_win](web::WebProgress const& p) {
							state_win->setString(fmt::format("Downloading... ({}%)", (int)p.downloadProgress().value_or(0.f)));
						});

						auto listener = new async::TaskHolder<web::WebResponse>;
						listener->spawn(
							dlReq.get(downloadUrl),
							[state_win, assetName, listener](web::WebResponse res) {
								listener->cancel();
								if (!res.ok()) return state_win->setString("Failed to download...");

								auto data = res.data();
								auto target = geode::dirs::getModsDir() / assetName;

								auto ok = file::writeBinary(target, data);
								if (ok.isErr()) {
									state_win->setString(fmt::format("Failed to save: {}", ok.unwrapErr()));
									return;
								}

								state_win->setString("New version installed. Please restart the game!");
								state_win->setTime(2.f);
								state_win->show();
								game::restart(true);
							}
						);
					}
				);
			}
		);

		return true;
	}
};
