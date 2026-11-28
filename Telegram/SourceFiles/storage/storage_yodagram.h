#pragma once

#include "data/data_msg_id.h"
#include "rpl/producer.h"
#include <QtGui/QColor>

#include <array>
#include <span>

class HistoryItem;
class PeerData;

namespace Storage {
class Account;

enum class YodagramMedia : uchar { None, Photo, Video, Round, Voice };

struct YodagramOptions {
	bool enabled = false;
	bool allChats = false;
	bool screenshots = false;
	quint32 color = 0xFFDB5B63;
	int opacity = 90;
	quint32 mediaTypes = 15;
	int messageMiB = 1024;
	int mediaMiB = 1024;
	int privateMiB = 10;
	int groupMiB = 5;
	int days = 30;

	friend bool operator==(const YodagramOptions&, const YodagramOptions&) = default;
};

struct YodagramChatOptions {
	bool capture = false;
	bool show = true;
	bool prefetch = false;
};

struct YodagramMessage {
	FullMsgId id;
	PeerId author;
	TimeId date = 0;
	MsgId topic;
	TimeId deletedAt = 0;
	QString text;
	bool outgoing = false;
	YodagramMedia media = YodagramMedia::None;
	QByteArray digest;
	QString mime;
	int width = 0;
	int height = 0;
	qint64 duration = 0;
};

class YodagramArchive final {
public:
	explicit YodagramArchive(Account &account);
	~YodagramArchive();

	[[nodiscard]] bool enabled() const;
	[[nodiscard]] YodagramOptions options() const;
	void setOptions(YodagramOptions options);
	[[nodiscard]] YodagramChatOptions chatOptions(PeerId peer) const;
	void setChatOptions(PeerId peer, YodagramChatOptions options);
	[[nodiscard]] bool shows(const PeerData &peer) const;
	[[nodiscard]] rpl::producer<bool> screenshotsAllowed() const;
	[[nodiscard]] bool canRemember(const HistoryItem &item) const;
	bool remember(HistoryItem &item, bool allowPrefetch = false);
	[[nodiscard]] bool takeRecentDeletion(FullMsgId id);
	[[nodiscard]] std::vector<FullMsgId> markDeleted(
		PeerId peer,
		std::span<const MsgId> ids);
	[[nodiscard]] std::vector<YodagramMessage> deleted(
		PeerId peer,
		TimeId first,
		TimeId last,
		MsgId topic = {},
		MsgId original = {});
	[[nodiscard]] QByteArray mediaBytes(const QByteArray &hash) const;
	[[nodiscard]] std::array<qint64, 4> mediaSizes() const;
	bool clearMedia(PeerId peer = {}, YodagramMedia type = {});
	bool remove(FullMsgId id);
	bool clear(PeerId peer = {});
	[[nodiscard]] qint64 size() const;

private:
	struct State;
	const std::unique_ptr<State> _state;
};
} // namespace Storage
