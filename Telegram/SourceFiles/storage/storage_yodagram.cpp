#include "storage/storage_yodagram.h"

#include "data/data_peer.h"
#include "data/data_document.h"
#include "data/data_document_media.h"
#include "data/data_file_origin.h"
#include "data/data_media_types.h"
#include "data/data_photo_media.h"
#include "history/history.h"
#include "history/history_item.h"
#include "rpl/variable.h"
#include "storage/details/storage_file_utilities.h"

#include <QtCore/QDir>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDateTime>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QSaveFile>
#include <sqlite3.h>

#include <future>

namespace Storage {
namespace {

constexpr auto kMiB = 1024LL * 1024;
constexpr auto kMaxText = 32768;
constexpr auto kMaxMedia = 10 * kMiB;

using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

Statement Prepare(sqlite3 *db, const char *sql) {
	auto result = static_cast<sqlite3_stmt*>(nullptr);
	if (db) {
		sqlite3_prepare_v2(db, sql, -1, &result, nullptr);
	}
	return Statement(result, sqlite3_finalize);
}

bool Execute(sqlite3 *db, const char *sql) {
	return db && sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

} // namespace

struct YodagramArchive::State {
	struct Pending {
		YodagramMessage message;
		QByteArray media;
	};
	using PendingBatch = base::flat_map<FullMsgId, Pending>;

	explicit State(Account &owner)
	: localKey(owner.peekLegacyLocalKey())
	, path(owner.basePath() + u"yodagram/"_q)
	, mediaPath(path + u"media/"_q)
	, flushTimer([=, this] { writeInBackground(); }) {
		details::FileReadDescriptor file;
		if (!key() || !details::ReadEncryptedFile(
				file, u"options"_q, path, key())) {
			return;
		}
		quint32 version = 0;
		if ((file.stream >> version).status() != QDataStream::Ok || version != 2) {
			return;
		}
		file.stream >> options.enabled >> options.allChats >> options.screenshots
			>> options.color >> options.opacity >> options.mediaTypes
			>> options.messageMiB >> options.mediaMiB >> options.privateMiB
			>> options.groupMiB >> options.days;
		quint32 count = 0;
		file.stream >> count;
		if (count > 50000) {
			options = {};
			return;
		}
		for (quint32 i = 0; i != count; ++i) {
			quint64 id = 0;
			auto value = YodagramChatOptions();
			file.stream >> id >> value.capture >> value.show >> value.prefetch;
			chats.emplace(PeerId(id), value);
		}
		if (file.stream.status() != QDataStream::Ok) {
			options = {};
			chats.clear();
		}
		normalize();
		screenshots = options.screenshots;
	}

	~State() {
		flush();
		if (db) {
			sqlite3_close(db);
		}
	}

	MTP::AuthKeyPtr key() const {
		return localKey;
	}

	void normalize() {
		options.opacity = std::clamp(options.opacity, 70, 100);
		options.messageMiB = std::clamp(options.messageMiB, 16, 1024);
		options.mediaMiB = std::clamp(options.mediaMiB, 0, 8192);
		options.privateMiB = std::clamp(options.privateMiB, 1, 10);
		options.groupMiB = std::clamp(options.groupMiB, 1, 5);
		options.days = std::clamp(options.days, 1, 365);
	}

	void saveSettings() {
		if (!key() || !QDir().mkpath(path)) {
			return;
		}
		details::EncryptedDescriptor data(0);
		data.stream << quint32(2) << options.enabled << options.allChats
			<< options.screenshots << options.color << options.opacity
			<< options.mediaTypes << options.messageMiB << options.mediaMiB
			<< options.privateMiB << options.groupMiB << options.days
			<< quint32(chats.size());
		for (const auto &[peer, value] : chats) {
			data.stream << quint64(peer.value)
				<< value.capture << value.show << value.prefetch;
		}
		details::FileWriteDescriptor file(u"options"_q, path, true);
		file.writeEncrypted(data, key());
	}

	bool open() {
		if (db) {
			return true;
		}
		if (!key() || !QDir().mkpath(path)) {
			return false;
		}
		const auto filename = (path + u"messages.sqlite"_q).toUtf8();
		if (sqlite3_open_v2(filename.constData(), &db,
				SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK
			|| !Execute(db,
				"PRAGMA auto_vacuum=INCREMENTAL;"
				"PRAGMA journal_mode=WAL;"
				"PRAGMA journal_size_limit=4194304;"
				"PRAGMA secure_delete=FAST;"
				"CREATE TABLE IF NOT EXISTS messages("
				"peer INTEGER NOT NULL, id INTEGER NOT NULL,"
				"date INTEGER NOT NULL, thread INTEGER NOT NULL,"
				" deleted INTEGER NOT NULL DEFAULT 0,"
				"payload BLOB NOT NULL, body BLOB, media BLOB, kind INTEGER NOT NULL,"
				" PRIMARY KEY(peer,id));"
				"CREATE INDEX IF NOT EXISTS message_lookup ON messages(id);"
				"CREATE INDEX IF NOT EXISTS archive_lookup"
				" ON messages(peer,deleted,date);"
				"CREATE INDEX IF NOT EXISTS message_age ON messages(date);"
				"CREATE INDEX IF NOT EXISTS deletion_age ON messages(deleted);"
				"CREATE INDEX IF NOT EXISTS media_reference ON messages(media);"
				"CREATE TABLE IF NOT EXISTS media_files("
				"hash BLOB PRIMARY KEY, bytes INTEGER NOT NULL,"
				" kind INTEGER NOT NULL, created INTEGER NOT NULL);")) {
			if (db) {
				sqlite3_close(db);
				db = nullptr;
			}
			return false;
		}
		trim();
		return true;
	}

	qint64 size() const {
		return QFileInfo(path + u"messages.sqlite"_q).size()
			+ QFileInfo(path + u"messages.sqlite-wal"_q).size()
			+ QFileInfo(path + u"messages.sqlite-shm"_q).size();
	}

	void trim() {
		const auto now = QDateTime::currentSecsSinceEpoch();
		if (now >= nextExpiryCheck) {
			const auto age = Prepare(db, "DELETE FROM messages WHERE"
				" (deleted=0 AND date<?1) OR (deleted>0 AND deleted<?1)");
			if (age) {
				sqlite3_bind_int64(age.get(), 1, now - options.days * 86400);
				if (sqlite3_step(age.get()) == SQLITE_DONE) {
					nextExpiryCheck = now + 60;
				}
			}
		}
		const auto limit = options.messageMiB * kMiB;
		if (size() > limit) {
			Execute(db, "PRAGMA wal_checkpoint(TRUNCATE)");
			while (size() > limit && Execute(db,
					"DELETE FROM messages WHERE rowid IN ("
					"SELECT rowid FROM messages ORDER BY date LIMIT 2048);")
				&& sqlite3_changes(db)) {
				Execute(db, "PRAGMA incremental_vacuum");
				Execute(db, "PRAGMA wal_checkpoint(TRUNCATE)");
			}
		}
		trimMedia();
	}

	QByteArray saveMedia(const QByteArray &bytes, YodagramMedia kind) {
		if (bytes.isEmpty() || !options.mediaMiB || !QDir().mkpath(mediaPath)) {
			return {};
		}
		const auto hash = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
		const auto name = mediaPath + QString::fromLatin1(hash.toHex());
		if (!QFileInfo::exists(name)) {
			details::EncryptedDescriptor data(uint32(bytes.size()) + 4);
			data.stream << bytes;
			const auto encrypted = details::PrepareEncrypted(data, key());
			auto file = QSaveFile(name);
			if (!file.open(QIODevice::WriteOnly)
				|| file.write(encrypted) != encrypted.size() || !file.commit()) {
				return {};
			}
		}
		const auto insert = Prepare(db,
			"INSERT OR IGNORE INTO media_files VALUES(?1,?2,?3,unixepoch())");
		if (!insert) {
			return {};
		}
		sqlite3_bind_blob(insert.get(), 1, hash.constData(), int(hash.size()), SQLITE_TRANSIENT);
		sqlite3_bind_int64(insert.get(), 2, QFileInfo(name).size());
		sqlite3_bind_int(insert.get(), 3, int(kind));
		return (sqlite3_step(insert.get()) == SQLITE_DONE) ? hash : QByteArray();
	}

	bool eraseMedia(const QByteArray &hash) {
		const auto unlink = Prepare(db, "UPDATE messages SET media=NULL WHERE media=?1");
		const auto erase = Prepare(db, "DELETE FROM media_files WHERE hash=?1");
		if (!unlink || !erase || hash.size() != 32) {
			return false;
		}
		const auto path = mediaPath + QString::fromLatin1(hash.toHex());
		if (QFileInfo::exists(path) && !QFile::remove(path)) {
			return false;
		}
		for (const auto statement : { unlink.get(), erase.get() }) {
			sqlite3_bind_blob(statement, 1, hash.constData(), int(hash.size()), SQLITE_TRANSIENT);
			if (sqlite3_step(statement) != SQLITE_DONE) {
				return false;
			}
		}
		return true;
	}

	void trimMedia() {
		const auto total = Prepare(db, "SELECT sum(bytes) FROM media_files");
		if (!total || sqlite3_step(total.get()) != SQLITE_ROW) {
			return;
		}
		auto bytes = sqlite3_column_int64(total.get(), 0);
		sqlite3_reset(total.get());
		const auto limit = options.mediaMiB * kMiB;
		while (true) {
			const auto oldest = Prepare(db,
				"SELECT hash,bytes FROM media_files WHERE ?1"
				" OR NOT EXISTS(SELECT 1 FROM messages WHERE media=hash)"
				" ORDER BY created,rowid LIMIT 1");
			if (!oldest) {
				break;
			}
			sqlite3_bind_int(oldest.get(), 1, bytes > limit);
			if (sqlite3_step(oldest.get()) != SQLITE_ROW) {
				break;
			}
			const auto hash = QByteArray(static_cast<const char*>(
				sqlite3_column_blob(oldest.get(), 0)), sqlite3_column_bytes(oldest.get(), 0));
			bytes -= sqlite3_column_int64(oldest.get(), 1);
			sqlite3_reset(oldest.get());
			if (!eraseMedia(hash)) {
				break;
			}
		}
	}

	void waitForWriter() {
		if (writer.valid()) {
			writer.wait();
		}
	}

	void writeInBackground() {
		if (pending.empty()) {
			return;
		}
		if (writer.valid()
			&& writer.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
			flushTimer.callOnce(100);
			return;
		}
		auto batch = std::make_shared<PendingBatch>(
			std::exchange(pending, PendingBatch()));
		pendingMediaBytes = 0;
		try {
			writer = std::async(std::launch::async,
				[this, batch] { writeBatch(*batch); });
		} catch (const std::system_error &) {
			writeBatch(*batch);
		}
	}

	void flush() {
		flushTimer.cancel();
		waitForWriter();
		if (!pending.empty()) {
			writeBatch(pending);
			pending.clear();
			pendingMediaBytes = 0;
		}
	}

	void writeBatch(const PendingBatch &batch) {
		if (!open() || !Execute(db, "BEGIN IMMEDIATE")) {
			return;
		}
		const auto statement = Prepare(db, "INSERT INTO messages"
			"(peer,id,date,payload,body,media,kind,thread)"
			" VALUES(?1,?2,?3,?4,?5,?6,?7,?8)"
			" ON CONFLICT(peer,id) DO UPDATE SET"
			" payload=excluded.payload, body=excluded.body,"
			" media=CASE WHEN messages.kind=excluded.kind"
			" THEN coalesce(excluded.media,messages.media) ELSE excluded.media END,"
			" kind=excluded.kind, thread=excluded.thread WHERE deleted=0");
		if (!statement) {
			Execute(db, "ROLLBACK");
			return;
		}
		for (const auto &[id, entry] : batch) {
			const auto &message = entry.message;
			details::EncryptedDescriptor data(0);
			data.stream << quint64(message.author.value)
				<< message.outgoing << message.mime
				<< message.width << message.height << message.duration;
			const auto blob = details::PrepareEncrypted(data, key());
			details::EncryptedDescriptor body(uint32(message.text.size()) * 2 + 4);
			body.stream << message.text;
			const auto text = details::PrepareEncrypted(body, key());
			const auto hash = saveMedia(entry.media, message.media);
			sqlite3_bind_int64(statement.get(), 1, id.peer.value);
			sqlite3_bind_int64(statement.get(), 2, id.msg.bare);
			sqlite3_bind_int(statement.get(), 3, message.date);
			sqlite3_bind_blob(statement.get(), 4, blob.constData(),
				int(blob.size()), SQLITE_TRANSIENT);
			sqlite3_bind_blob(statement.get(), 5, text.constData(),
				int(text.size()), SQLITE_TRANSIENT);
			if (hash.isEmpty()) {
				sqlite3_bind_null(statement.get(), 6);
			} else {
				sqlite3_bind_blob(statement.get(), 6, hash.constData(),
					int(hash.size()), SQLITE_TRANSIENT);
			}
			sqlite3_bind_int(statement.get(), 7, int(message.media));
			sqlite3_bind_int64(statement.get(), 8, message.topic.bare);
			if (sqlite3_step(statement.get()) != SQLITE_DONE) {
				sqlite3_reset(statement.get());
				Execute(db, "ROLLBACK");
				return;
			}
			sqlite3_reset(statement.get());
		}
		if (!Execute(db, "COMMIT")) {
			Execute(db, "ROLLBACK");
		}
		trim();
	}

	const MTP::AuthKeyPtr localKey;
	const QString path;
	const QString mediaPath;
	base::Timer flushTimer;
	sqlite3 *db = nullptr;
	YodagramOptions options;
	base::flat_map<PeerId, YodagramChatOptions> chats;
	base::flat_map<FullMsgId, qint64> recentDeletions;
	rpl::variable<bool> screenshots = false;
	PendingBatch pending;
	std::future<void> writer;
	qint64 pendingMediaBytes = 0;
	qint64 nextExpiryCheck = 0;
};

YodagramArchive::YodagramArchive(Account &account)
: _state(std::make_unique<State>(account)) {
}

YodagramArchive::~YodagramArchive() = default;

bool YodagramArchive::enabled() const {
	return _state->options.enabled;
}

YodagramOptions YodagramArchive::options() const {
	return _state->options;
}

void YodagramArchive::setOptions(YodagramOptions options) {
	_state->flush();
	_state->options = options;
	_state->normalize();
	_state->nextExpiryCheck = 0;
	_state->screenshots = _state->options.screenshots;
	_state->saveSettings();
	if (_state->db) {
		_state->trim();
	}
}

YodagramChatOptions YodagramArchive::chatOptions(PeerId peer) const {
	const auto i = _state->chats.find(peer);
	return (i == _state->chats.end())
		? YodagramChatOptions{
			.capture = peerIsUser(peer) || _state->options.allChats,
			.prefetch = peerIsUser(peer),
		}
		: i->second;
}

void YodagramArchive::setChatOptions(PeerId peer, YodagramChatOptions options) {
	_state->chats[peer] = options;
	_state->saveSettings();
}

bool YodagramArchive::shows(const PeerData &peer) const {
	return enabled() && peer.allowsForwarding() && !peer.messagesTTL()
		&& chatOptions(peer.id).show;
}

rpl::producer<bool> YodagramArchive::screenshotsAllowed() const {
	return _state->screenshots.value();
}

bool YodagramArchive::canRemember(const HistoryItem &item) const {
	const auto peer = item.history()->peer;
	return enabled()
		&& chatOptions(peer->id).capture
		&& item.isRegular()
		&& !item.isService()
		&& !item.isEphemeral()
		&& !item.ttlDestroyAt()
		&& !item.forbidsSaving()
		&& peer->allowsForwarding()
		&& !peer->messagesTTL()
		&& (!item.media() || !item.media()->ttlSeconds());
}

bool YodagramArchive::remember(HistoryItem &item, bool allowPrefetch) {
	if (!canRemember(item)) {
		return false;
	}
	const auto peer = item.history()->peer;
	auto message = YodagramMessage{
		.id = item.fullId(),
		.author = item.author()->id,
		.date = item.date(),
		.topic = peer->isForum() ? item.topicRootId() : item.replyToTop(),
		.text = item.originalText().text.left(kMaxText),
		.outgoing = item.out(),
	};
	auto bytes = QByteArray();
	const auto limit = (peer->isUser()
		? _state->options.privateMiB : _state->options.groupMiB) * kMiB;
	const auto wants = [&](YodagramMedia type) {
		return _state->options.mediaMiB > 0
			&& (_state->options.mediaTypes & (1U << (int(type) - 1)));
	};
	const auto prefetch = allowPrefetch && chatOptions(peer->id).prefetch;
	if (const auto media = item.media()) {
		if (const auto photo = media->photo(); photo && !media->webpage()) {
			message.media = YodagramMedia::Photo;
			message.width = photo->width();
			message.height = photo->height();
			if (wants(message.media)) {
				const auto view = photo->activeMediaView();
				if (view && view->loaded()) {
					bytes = view->imageBytes(Data::PhotoSize::Large);
				}
				const auto size = photo->imageByteSize(Data::PhotoSize::Large);
				if (bytes.isEmpty() && prefetch && !photo->loading()
					&& size > 0 && size <= limit) {
					item.setYodagramMediaView(photo->createMediaView());
					photo->load(item.fullId(), LoadFromCloudOrLocal, true);
				}
			}
		} else if (const auto document = media->document();
				document && !media->webpage()) {
			message.media = document->isVoiceMessage() ? YodagramMedia::Voice
				: document->isVideoMessage() ? YodagramMedia::Round
				: document->isVideoFile() ? YodagramMedia::Video
				: YodagramMedia::None;
			message.mime = document->mimeString();
			message.width = document->dimensions.width();
			message.height = document->dimensions.height();
			message.duration = document->hasDuration() ? document->duration() : 0;
			if (message.media != YodagramMedia::None && wants(message.media)
				&& document->size > 0 && document->size <= limit) {
				if (const auto view = document->activeMediaView()) {
					bytes = view->bytes();
				}
				if (bytes.isEmpty()) {
					auto file = QFile(document->filepath(true));
					if (!file.fileName().isEmpty() && file.open(QIODevice::ReadOnly)
						&& file.size() == document->size) {
						bytes = file.read(limit + 1);
					}
				}
				if (bytes.isEmpty() && prefetch && !document->loading()) {
					item.setYodagramMediaView(document->createMediaView());
					document->save(item.fullId(), QString(), LoadFromCloudOrLocal, true);
				}
			}
		}
	}
	if (message.text.isEmpty() && message.media == YodagramMedia::None) {
		return false;
	}
	if (bytes.size() > limit || _state->pendingMediaBytes >= 24 * kMiB) {
		bytes.clear();
	}
	const auto id = message.id;
	auto &pending = _state->pending[id];
	if (!bytes.isEmpty() || pending.message.media != message.media) {
		_state->pendingMediaBytes += bytes.size() - pending.media.size();
		pending.media = std::move(bytes);
	}
	pending.message = std::move(message);
	if (_state->pending.size() >= 4096) {
		_state->flush();
	} else if (_state->pending.size() >= 128 || _state->pendingMediaBytes >= 24 * kMiB) {
		_state->writeInBackground();
	} else if (!_state->flushTimer.isActive()) {
		_state->flushTimer.callOnce(400);
	}
	return true;
}

bool YodagramArchive::takeRecentDeletion(FullMsgId id) {
	if (!enabled() || !chatOptions(id.peer).capture) {
		return false;
	}
	const auto key = FullMsgId(peerIsChannel(id.peer) ? id.peer : PeerId(), id.msg);
	const auto i = _state->recentDeletions.find(key);
	if (i == _state->recentDeletions.end()) {
		return false;
	}
	const auto fresh = i->second > QDateTime::currentSecsSinceEpoch();
	_state->recentDeletions.erase(i);
	return fresh;
}

std::vector<FullMsgId> YodagramArchive::markDeleted(
		PeerId peer,
		std::span<const MsgId> ids) {
	auto result = std::vector<FullMsgId>();
	if (!enabled() || ids.empty()) {
		return result;
	}
	const auto now = QDateTime::currentSecsSinceEpoch();
	auto &recent = _state->recentDeletions;
	for (auto i = recent.begin(); i != recent.end();) {
		i = (i->second <= now || recent.size() >= 4096)
			? recent.erase(i) : std::next(i);
	}
	_state->flush();
	const auto db = _state->open() ? _state->db : nullptr;
	const auto statement = Prepare(db, peer
		? "UPDATE messages SET deleted=unixepoch() WHERE peer=?1 AND id=?2"
		  " AND deleted=0 RETURNING peer"
		: "UPDATE messages SET deleted=unixepoch() WHERE peer!=?1 AND id=?2"
		  " AND deleted=0 AND (peer >> 48 & 255) IN (0,1) RETURNING peer");
	if (!statement || !Execute(db, "BEGIN IMMEDIATE")) {
		return result;
	}
	sqlite3_bind_int64(statement.get(), 1, peer.value);
	for (const auto id : ids) {
		sqlite3_bind_int64(statement.get(), 2, id.bare);
		auto status = sqlite3_step(statement.get());
		for (; status == SQLITE_ROW; status = sqlite3_step(statement.get())) {
			result.emplace_back(
				PeerId(uint64(sqlite3_column_int64(statement.get(), 0))),
				id);
		}
		sqlite3_reset(statement.get());
		if (status != SQLITE_DONE) {
			Execute(db, "ROLLBACK");
			return {};
		}
	}
	if (!Execute(db, "COMMIT")) {
		Execute(db, "ROLLBACK");
		return {};
	}
	const auto matched = [&] {
		auto set = base::flat_set<MsgId>();
		for (const auto &id : result) {
			set.emplace(id.msg);
		}
		return set;
	}();
	for (const auto id : ids) {
		if (!matched.contains(id) && recent.size() < 4096) {
			recent[FullMsgId(peer, id)] = now + 120;
		}
	}
	return result;
}

std::vector<YodagramMessage> YodagramArchive::deleted(
		PeerId peer,
		TimeId first,
		TimeId last,
		MsgId topic,
		MsgId original) {
	auto result = std::vector<YodagramMessage>();
	_state->waitForWriter();
	if (!enabled() || !_state->open()) {
		return result;
	}
	const auto statement = Prepare(_state->db,
		"SELECT id,date,payload,media,kind,body,thread,deleted FROM messages"
		" WHERE peer=?1 AND deleted>=unixepoch()-?5 AND date BETWEEN ?2 AND ?3"
		" AND (?4=0 OR thread=?4) AND (?6=0 OR id=?6)"
		" ORDER BY date DESC,id DESC LIMIT 250");
	if (!statement) {
		return result;
	}
	sqlite3_bind_int64(statement.get(), 1, peer.value);
	sqlite3_bind_int(statement.get(), 2, first);
	sqlite3_bind_int(statement.get(), 3, last);
	sqlite3_bind_int64(statement.get(), 4, topic.bare);
	sqlite3_bind_int(statement.get(), 5, _state->options.days * 86400);
	sqlite3_bind_int64(statement.get(), 6, original.bare);
	while (sqlite3_step(statement.get()) == SQLITE_ROW) {
		const auto size = sqlite3_column_bytes(statement.get(), 2);
		if (size <= 0 || size > 2 * kMaxText + 2048) {
			continue;
		}
		const auto raw = static_cast<const char*>(sqlite3_column_blob(
			statement.get(), 2));
		details::EncryptedDescriptor plain;
		if (!details::DecryptLocal(plain,
				QByteArray::fromRawData(raw, size), _state->key())) {
			continue;
		}
		quint64 author = 0;
		auto item = YodagramMessage {
			.id = { peer, MsgId(sqlite3_column_int64(statement.get(), 0)) },
			.date = sqlite3_column_int(statement.get(), 1),
			.topic = MsgId(sqlite3_column_int64(statement.get(), 6)),
			.deletedAt = sqlite3_column_int(statement.get(), 7),
		};
		plain.stream >> author >> item.outgoing >> item.mime
			>> item.width >> item.height >> item.duration;
		if (plain.stream.status() == QDataStream::Ok) {
			const auto bodySize = sqlite3_column_bytes(statement.get(), 5);
			if (bodySize > 0 && bodySize <= 2 * kMaxText + 64) {
				const auto body = static_cast<const char*>(sqlite3_column_blob(
					statement.get(), 5));
				details::EncryptedDescriptor text;
				if (details::DecryptLocal(text, QByteArray::fromRawData(body, bodySize),
						_state->key())) {
					text.stream >> item.text;
				}
			}
			item.author.value = author;
			item.media = YodagramMedia(std::clamp(sqlite3_column_int(
				statement.get(), 4), 0, int(YodagramMedia::Voice)));
			if (sqlite3_column_bytes(statement.get(), 3) == 32) {
				item.digest = QByteArray(static_cast<const char*>(
					sqlite3_column_blob(statement.get(), 3)), 32);
			}
			result.push_back(std::move(item));
		}
	}
	return result;
}

QByteArray YodagramArchive::mediaBytes(const QByteArray &hash) const {
	if (hash.size() != 32 || !_state->key()) {
		return {};
	}
	auto file = QFile(_state->mediaPath + QString::fromLatin1(hash.toHex()));
	if (!file.open(QIODevice::ReadOnly) || file.size() > kMaxMedia + 64) {
		return {};
	}
	details::EncryptedDescriptor plain;
	if (!details::DecryptLocal(plain, file.read(kMaxMedia + 64), _state->key())) {
		return {};
	}
	auto bytes = QByteArray();
	plain.stream >> bytes;
	return plain.stream.status() == QDataStream::Ok ? bytes : QByteArray();
}

std::array<qint64, 4> YodagramArchive::mediaSizes() const {
	auto result = std::array<qint64, 4>{};
	_state->waitForWriter();
	if (QFileInfo::exists(_state->path + u"messages.sqlite"_q) && _state->open()) {
		const auto statement = Prepare(_state->db,
			"SELECT kind,sum(bytes) FROM media_files GROUP BY kind");
		while (statement && sqlite3_step(statement.get()) == SQLITE_ROW) {
			const auto index = sqlite3_column_int(statement.get(), 0) - 1;
			if (index >= 0 && index < int(result.size())) {
				result[index] = sqlite3_column_int64(statement.get(), 1);
			}
		}
	}
	return result;
}

bool YodagramArchive::clearMedia(PeerId peer, YodagramMedia type) {
	_state->flush();
	const auto db = _state->open() ? _state->db : nullptr;
	const auto statement = Prepare(db, "UPDATE messages SET media=NULL"
		" WHERE (?1=0 OR peer=?1) AND (?2=0 OR kind=?2)");
	if (!statement) {
		return false;
	}
	sqlite3_bind_int64(statement.get(), 1, peer.value);
	sqlite3_bind_int(statement.get(), 2, int(type));
	const auto result = sqlite3_step(statement.get()) == SQLITE_DONE;
	_state->trimMedia();
	return result;
}

bool YodagramArchive::remove(FullMsgId id) {
	_state->flush();
	const auto statement = Prepare(_state->open() ? _state->db : nullptr,
		"DELETE FROM messages WHERE peer=?1 AND id=?2");
	if (!statement) {
		return false;
	}
	sqlite3_bind_int64(statement.get(), 1, id.peer.value);
	sqlite3_bind_int64(statement.get(), 2, id.msg.bare);
	const auto result = sqlite3_step(statement.get()) == SQLITE_DONE;
	_state->trimMedia();
	return result;
}

bool YodagramArchive::clear(PeerId peer) {
	_state->flush();
	const auto db = _state->open() ? _state->db : nullptr;
	const auto statement = Prepare(db,
		"DELETE FROM messages WHERE (?1=0 OR peer=?1) AND media IS NULL");
	const auto erase = Prepare(db,
		"UPDATE messages SET body=NULL WHERE (?1=0 OR peer=?1)");
	if (!statement || !erase || !Execute(db, "BEGIN IMMEDIATE")) {
		return false;
	}
	sqlite3_bind_int64(statement.get(), 1, peer.value);
	sqlite3_bind_int64(erase.get(), 1, peer.value);
	const auto result = sqlite3_step(statement.get()) == SQLITE_DONE
		&& sqlite3_step(erase.get()) == SQLITE_DONE
		&& Execute(db, "COMMIT");
	if (result) {
		Execute(db, "PRAGMA incremental_vacuum; PRAGMA wal_checkpoint(TRUNCATE)");
	} else {
		Execute(db, "ROLLBACK");
	}
	return result;
}

qint64 YodagramArchive::size() const {
	return _state->size();
}

} // namespace Storage
