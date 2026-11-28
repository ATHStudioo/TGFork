#include "settings/sections/settings_yodagram.h"

#include "data/data_histories.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "lang/lang_keys.h"
#include "main/main_session.h"
#include "storage/storage_account.h"
#include "storage/storage_yodagram.h"
#include "ui/boxes/confirm_box.h"
#include "ui/layers/generic_box.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/checkbox.h"
#include "ui/widgets/labels.h"
#include "window/window_session_controller.h"

#include <QtWidgets/QColorDialog>
#include <QtWidgets/QInputDialog>
#include <QtWidgets/QLineEdit>

#include "styles/style_layers.h"
#include "styles/style_settings.h"

namespace Settings {
namespace {

using ArchiveOptions = Storage::YodagramOptions;
using ChatOptions = Storage::YodagramChatOptions;
using Media = Storage::YodagramMedia;

void Button(not_null<Ui::GenericBox*> box, QString text, Fn<void()> clicked) {
	box->addRow(object_ptr<Ui::SettingsButton>(
		box, rpl::single(std::move(text)), st::settingsButtonNoIcon)
	)->setClickedCallback(std::move(clicked));
}

void Toggle(
		not_null<Ui::GenericBox*> box,
		QString text,
		bool initial,
		Fn<void(bool)> changed) {
	const auto control = box->addRow(object_ptr<Ui::Checkbox>(
		box, std::move(text), initial), st::boxRowPadding);
	control->checkedChanges() | rpl::on_next(std::move(changed), box->lifetime());
}

void ShowArchived(
		not_null<Window::SessionController*> controller,
		PeerId peer,
		const QString &search) {
	const auto session = &controller->session();
	controller->show(Box([=](not_null<Ui::GenericBox*> box) {
		box->setTitle(rpl::single(u"Recently deleted"_q));
		box->setWidth(st::boxWideWidth);
		const auto chat = session->data().peerLoaded(peer);
		const auto entries = (chat && chat->allowsForwarding() && !chat->messagesTTL())
			? session->local().yodagram().deleted(peer, 0, std::numeric_limits<TimeId>::max())
			: std::vector<Storage::YodagramMessage>();
		auto shown = 0;
		for (const auto &entry : entries) {
			if (!search.isEmpty() && !entry.text.contains(search, Qt::CaseInsensitive)) {
				continue;
			}
			const auto date = QDateTime::fromSecsSinceEpoch(entry.date);
			const auto deleted = QDateTime::fromSecsSinceEpoch(entry.deletedAt);
			const auto text = u"%1 · Deleted %2\n"_q.arg(
				date.toString(Qt::ISODate), deleted.toString(Qt::ISODate))
				+ (entry.text.isEmpty() ? u"Media"_q : entry.text);
			box->addRow(object_ptr<Ui::FlatLabel>(box, text, st::boxLabel),
				st::boxRowPadding);
			if (++shown == 50) {
				break;
			}
		}
		if (!shown) {
			box->addRow(object_ptr<Ui::FlatLabel>(
				box, u"No saved deleted messages"_q, st::boxLabel), st::boxRowPadding);
		}
		box->addButton(tr::lng_box_ok(), [=] { box->closeBox(); });
	}));
}

} // namespace

void ShowYodagramSettings(
		not_null<Window::SessionController*> controller,
		PeerId peer) {
	const auto session = &controller->session();
	controller->show(Box([=](not_null<Ui::GenericBox*> box) {
		auto &archive = session->local().yodagram();
		box->setTitle(rpl::single(u"Yodagram"_q));
		box->setWidth(st::boxWideWidth);
		const auto update = [=](Fn<void(ArchiveOptions&)> change) {
			auto &archive = session->local().yodagram();
			auto options = archive.options();
			change(options);
			archive.setOptions(options);
			session->data().histories().refreshYodagramViews();
		};
		const auto size = box->addRow(object_ptr<Ui::FlatLabel>(
			box, QString(), st::boxLabel), st::boxRowPadding);
		const auto sizes = [=] {
			auto &archive = session->local().yodagram();
			const auto files = archive.mediaSizes();
			const auto format = [](qint64 bytes) {
				return QString::number(double(bytes) / (1024 * 1024), 'f', 1);
			};
			size->setText(
				u"Database %1 MiB · photos %2 · videos %3 · circles %4 · voice %5 MiB"_q
				.arg(format(archive.size()), format(files[0]), format(files[1]),
					format(files[2]), format(files[3])));
		};
		sizes();
		const auto clear = [=](QString title, bool files, Media type = {}) {
			controller->show(Ui::MakeConfirmBox({
				.text = { std::move(title) },
				.confirmed = crl::guard(size, [=](Fn<void()> close) {
					close();
					auto &archive = session->local().yodagram();
					if (files ? archive.clearMedia(peer, type) : archive.clear(peer)) {
						session->data().histories().refreshYodagramViews();
						sizes();
					}
				}),
				.confirmText = tr::lng_box_delete(),
				.confirmStyle = &st::attentionBoxButton,
			}));
		};
		if (peer) {
			const auto initial = archive.chatOptions(peer);
			const auto change = [=](bool ChatOptions::*field, bool value) {
				auto &archive = session->local().yodagram();
				auto options = archive.chatOptions(peer);
				options.*field = value;
				archive.setChatOptions(peer, options);
				session->data().histories().refreshYodagramViews();
			};
			Toggle(box, u"Archive this chat"_q, initial.capture,
				[=](bool value) { change(&ChatOptions::capture, value); });
			Toggle(box, u"Show deleted messages"_q, initial.show,
				[=](bool value) { change(&ChatOptions::show, value); });
			Toggle(box, u"Download small attachments in advance"_q, initial.prefetch,
				[=](bool value) { change(&ChatOptions::prefetch, value); });
			Button(box, u"Recently deleted"_q, [=] { ShowArchived(controller, peer, {}); });
			Button(box, u"Search deleted messages"_q, [=] {
				const auto weak = base::make_weak(box);
				auto ok = false;
				const auto query = QInputDialog::getText(box, u"Yodagram"_q,
					u"Text to find"_q, QLineEdit::Normal, {}, &ok);
				if (ok && weak) {
					ShowArchived(controller, peer, query.trimmed());
				}
			});
		} else {
			const auto initial = archive.options();
			const auto toggle = [&](QString text, bool ArchiveOptions::*field) {
				Toggle(box, std::move(text), initial.*field, [=](bool value) {
					update([=](ArchiveOptions &options) { options.*field = value; });
				});
			};
			toggle(u"Keep deleted messages"_q, &ArchiveOptions::enabled);
			toggle(u"Archive all eligible chats"_q, &ArchiveOptions::allChats);
			toggle(u"Allow screenshots of protected chats and posts"_q,
				&ArchiveOptions::screenshots);
			Button(box, u"Marker color"_q, [=] {
				const auto weak = base::make_weak(box);
				const auto color = QColorDialog::getColor(QColor::fromRgba(
					session->local().yodagram().options().color), box);
				if (color.isValid() && weak) {
					update([=](ArchiveOptions &options) { options.color = color.rgba(); });
				}
			});
			const auto number = [&](QString title, int ArchiveOptions::*field,
					int min, int max) {
				Button(box, title, [=] {
					const auto weak = base::make_weak(box);
					auto ok = false;
					const auto value = QInputDialog::getInt(box, u"Yodagram"_q, title,
						session->local().yodagram().options().*field, min, max, 1, &ok);
					if (ok && weak) {
						update([=](ArchiveOptions &options) { options.*field = value; });
						sizes();
					}
				});
			};
			number(u"Message opacity (%)"_q, &ArchiveOptions::opacity, 70, 100);
			number(u"Database quota (MiB)"_q, &ArchiveOptions::messageMiB, 16, 1024);
			number(u"Media quota (MiB)"_q, &ArchiveOptions::mediaMiB, 0, 8192);
			number(u"Attachment limit in DMs (MiB)"_q, &ArchiveOptions::privateMiB, 1, 10);
			number(u"Attachment limit in groups and channels (MiB)"_q,
				&ArchiveOptions::groupMiB, 1, 5);
			number(u"Keep messages for (days)"_q, &ArchiveOptions::days, 1, 365);
			const auto types = std::array{
				u"photos"_q, u"videos"_q, u"video circles"_q, u"voice messages"_q,
			};
			for (auto index = 0; index != int(types.size()); ++index) {
				const auto bit = quint32(1) << index;
				Toggle(box, u"Save %1"_q.arg(types[index]), (initial.mediaTypes & bit) != 0,
					[=](bool value) {
						update([=](ArchiveOptions &options) {
							options.mediaTypes = value ? (options.mediaTypes | bit)
								: (options.mediaTypes & ~bit);
						});
					});
				Button(box, u"Clear %1"_q.arg(types[index]), [=] {
					clear(u"Clear saved %1?"_q.arg(types[index]), true, Media(index + 1));
				});
			}
		}
		Button(box, u"Clear saved media"_q, [=] { clear(u"Clear saved media?"_q, true); });
		Button(box, u"Clear archive text"_q, [=] { clear(u"Clear saved text?"_q, false); });
		box->addButton(tr::lng_box_ok(), [=] { box->closeBox(); });
	}));
}

} // namespace Settings
