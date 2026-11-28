#include "settings/sections/settings_yodagram.h"

#include "data/data_histories.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "lang/lang_instance.h"
#include "lang/lang_keys.h"
#include "main/main_session.h"
#include "settings/settings_builder.h"
#include "settings/settings_common_session.h"
#include "storage/storage_account.h"
#include "storage/storage_yodagram.h"
#include "ui/boxes/confirm_box.h"
#include "ui/layers/generic_box.h"
#include "ui/vertical_list.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/color_editor.h"
#include "ui/widgets/continuous_sliders.h"
#include "ui/widgets/fields/input_field.h"
#include "ui/widgets/labels.h"
#include "ui/wrap/vertical_layout.h"
#include "window/window_session_controller.h"

#include "styles/style_layers.h"
#include "styles/style_menu_icons.h"
#include "styles/style_settings.h"

namespace Settings {
namespace {

using ArchiveOptions = Storage::YodagramOptions;
using ChatOptions = Storage::YodagramChatOptions;
using Media = Storage::YodagramMedia;
using Builder::SectionBuilder;

enum class Page { Main, Appearance, Media, Storage };

Type PageId(Page page);

QString Label(QString english, QString russian) {
	return Lang::GetInstance().id() == u"ru"_q ? russian : english;
}

void ShowArchived(
		not_null<Window::SessionController*> controller,
		PeerId peer,
		const QString &search) {
	const auto session = &controller->session();
	controller->show(Box([=](not_null<Ui::GenericBox*> box) {
		box->setTitle(rpl::single(Label(u"Recently deleted"_q, u"Недавно удалённые"_q)));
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
			const auto text = Label(u"%1 · Deleted %2\n"_q, u"%1 · Удалено %2\n"_q).arg(
				date.toString(Qt::ISODate), deleted.toString(Qt::ISODate))
				+ (entry.text.isEmpty() ? Label(u"Media"_q, u"Медиа"_q) : entry.text);
			box->addRow(object_ptr<Ui::FlatLabel>(box, text, st::boxLabel),
				st::boxRowPadding);
			if (++shown == 50) {
				break;
			}
		}
		if (!shown) {
			box->addRow(object_ptr<Ui::FlatLabel>(
				box,
				Label(u"No saved deleted messages"_q, u"Нет сохранённых удалённых сообщений"_q),
				st::boxLabel), st::boxRowPadding);
		}
		box->addButton(tr::lng_box_ok(), [=] { box->closeBox(); });
	}));
}

void EditValue(
		not_null<Window::SessionController*> controller,
		QString title,
		QString placeholder,
		QString current,
		Fn<bool(QString)> accept,
		bool digits = false) {
	controller->show(Box([=](not_null<Ui::GenericBox*> box) {
		box->setTitle(rpl::single(title));
		const auto field = box->addRow(object_ptr<Ui::InputField>(
			box, st::defaultInputField, rpl::single(placeholder), current));
		if (digits) {
			field->setInputMethodHints(Qt::ImhDigitsOnly);
		}
		box->setFocusCallback([=] {
			field->setFocusFast();
			field->selectAll();
		});
		const auto save = [=] {
			const auto weak = base::make_weak(box);
			if (accept(field->getLastText().trimmed())) {
				if (weak) {
					box->closeBox();
				}
			} else if (weak) {
				field->showError();
			}
		};
		field->submits() | rpl::on_next(save, field->lifetime());
		box->addButton(tr::lng_settings_save(), save);
		box->addButton(tr::lng_cancel(), [=] { box->closeBox(); });
	}));
}

void Toggle(
		SectionBuilder &builder,
		QString title,
		bool value,
		Fn<void(bool)> change) {
	const auto row = builder.addButton({
		.title = rpl::single(std::move(title)),
		.st = &st::settingsButtonNoIcon,
		.toggled = rpl::single(value),
	});
	row->toggledValue() | rpl::skip(1) | rpl::on_next(
		std::move(change), row->lifetime());
}

using ChangeOptions = Fn<void(Fn<void(ArchiveOptions&)>)>;

void Number(
		SectionBuilder &builder,
		QString title,
		QString units,
		int ArchiveOptions::*field,
		int minimum,
		int maximum,
		rpl::variable<ArchiveOptions> &options,
		ChangeOptions change) {
	const auto controller = builder.controller();
	const auto weak = base::make_weak(builder.container());
	const auto state = &options;
	builder.addButton({
		.title = rpl::single(title),
		.st = &st::settingsButtonNoIcon,
		.label = options.value() | rpl::map([=](const ArchiveOptions &value) {
			return QString::number(value.*field) + units;
		}),
		.onClick = [=] {
			EditValue(controller, title, u"%1–%2"_q.arg(minimum).arg(maximum),
				QString::number(state->current().*field),
				[=](QString text) {
					auto ok = false;
					const auto value = text.toInt(&ok);
					if (!weak || !ok || value < minimum || value > maximum) {
						return false;
					}
					change([=](ArchiveOptions &settings) { settings.*field = value; });
					return true;
				}, true);
		},
	});
}

void ClearButton(
		SectionBuilder &builder,
		PeerId peer,
		QString title,
		bool files,
		Media kind,
		Fn<void()> refresh) {
	const auto controller = builder.controller();
	const auto parent = builder.container();
	builder.addButton({
		.title = rpl::single(title),
		.st = &st::settingsButtonNoIcon,
		.onClick = [=] {
			controller->show(Ui::MakeConfirmBox({
				.text = { title + u"?"_q },
				.confirmed = crl::guard(parent, [=](Fn<void()> close) {
					close();
					auto &session = controller->session();
					auto &archive = session.local().yodagram();
					if (files ? archive.clearMedia(peer, kind) : archive.clear(peer)) {
						session.data().histories().refreshYodagramViews();
						refresh();
					}
				}),
				.confirmText = tr::lng_box_delete(),
				.confirmStyle = &st::attentionBoxButton,
			}));
		},
	});
}

QString PageTitle(Page page) {
	switch (page) {
	case Page::Main: return u"Yodagram"_q;
	case Page::Appearance: return Label(u"Appearance"_q, u"Оформление"_q);
	case Page::Media: return Label(u"Media"_q, u"Медиа"_q);
	case Page::Storage: return Label(u"Archive storage"_q, u"Хранилище архива"_q);
	}
	Unexpected("Yodagram settings page");
}

const auto kMediaCount = 4;
std::array<QString, kMediaCount> MediaLabels() {
	return {
		Label(u"Photos"_q, u"Фото"_q),
		Label(u"Videos"_q, u"Видео"_q),
		Label(u"Video circles"_q, u"Кружки"_q),
		Label(u"Voice messages"_q, u"Голосовые сообщения"_q),
	};
}

template <Page page>
class YodagramSection final : public Section<YodagramSection<page>> {
public:
	YodagramSection(
			QWidget *parent,
			not_null<Window::SessionController*> controller)
	: Section<YodagramSection<page>>(parent, controller) {
		const auto content = Ui::CreateChild<Ui::VerticalLayout>(this);
		auto builder = SectionBuilder(Builder::WidgetContext{
			.container = content,
			.controller = controller,
			.showOther = this->showOtherMethod(),
		});
		auto &session = controller->session();
		auto &archive = session.local().yodagram();
		const auto options = content->lifetime().make_state<rpl::variable<ArchiveOptions>>(
			archive.options());
		const auto change = [=, &session, &archive](Fn<void(ArchiveOptions&)> apply) {
			auto value = archive.options();
			apply(value);
			archive.setOptions(value);
			*options = archive.options();
			session.data().histories().refreshYodagramViews();
		};
		builder.addDivider();
		if constexpr (page == Page::Main) {
			using Field = bool ArchiveOptions::*;
			const auto toggle = [&](QString title, Field field) {
				Toggle(builder, title, options->current().*field, [=](bool value) {
					change([=](ArchiveOptions &settings) { settings.*field = value; });
				});
			};
			builder.addSubsectionTitle(rpl::single(Label(
				u"Deleted messages"_q, u"Удалённые сообщения"_q)));
			toggle(Label(u"Keep deleted messages"_q, u"Сохранять удалённые сообщения"_q),
				&ArchiveOptions::enabled);
			toggle(Label(u"Include groups and channels"_q, u"Включить группы и каналы"_q),
				&ArchiveOptions::allChats);
			builder.addDividerText(rpl::single(Label(
				u"When enabled, personal chats are included automatically."_q,
				u"Личные чаты сохраняются автоматически, когда архив включён."_q)));
			builder.addSectionButton({
				.title = rpl::single(PageTitle(Page::Appearance)),
				.targetSection = PageId(Page::Appearance),
				.icon = { &st::menuIconChangeColors },
			});
			builder.addSectionButton({
				.title = rpl::single(PageTitle(Page::Media)),
				.targetSection = PageId(Page::Media),
				.icon = { &st::menuIconPhoto },
			});
			builder.addSectionButton({
				.title = rpl::single(PageTitle(Page::Storage)),
				.targetSection = PageId(Page::Storage),
				.icon = { &st::menuIconStorage },
			});
			builder.addDivider();
			builder.addSubsectionTitle(rpl::single(Label(u"Privacy"_q, u"Конфиденциальность"_q)));
			toggle(Label(u"Allow screenshots of protected chats"_q,
				u"Разрешить снимки защищённых чатов"_q), &ArchiveOptions::screenshots);
		} else if constexpr (page == Page::Appearance) {
			builder.addSubsectionTitle(rpl::single(Label(u"Deleted message"_q, u"Удалённое сообщение"_q)));
			builder.addButton({
				.title = rpl::single(Label(u"Marker color"_q, u"Цвет крестика"_q)),
				.st = &st::settingsButtonNoIcon,
				.label = options->value() | rpl::map([](const ArchiveOptions &value) {
					return QColor::fromRgba(value.color).name().toUpper();
				}),
				.onClick = [=] {
					controller->show(Box([=](not_null<Ui::GenericBox*> box) {
						const auto editor = box->addRow(object_ptr<ColorEditor>(
							box, ColorEditor::Mode::HSL,
							QColor::fromRgba(options->current().color)));
						const auto save = crl::guard(content, [=] {
							const auto color = editor->color().rgba();
							change([=](ArchiveOptions &settings) { settings.color = color; });
							box->closeBox();
						});
						editor->submitRequests() | rpl::on_next(save, editor->lifetime());
						box->setFocusCallback([=] { editor->setInnerFocus(); });
						box->setTitle(rpl::single(Label(u"Marker color"_q, u"Цвет крестика"_q)));
						box->setWidth(editor->width());
						box->addButton(tr::lng_settings_save(), save);
						box->addButton(tr::lng_cancel(), [=] { box->closeBox(); });
					}));
				},
			});
			const auto opacityTitle = Label(u"Message opacity"_q, u"Непрозрачность сообщения"_q);
			builder.addSubsectionTitle(rpl::single(opacityTitle));
			auto opacity = MakeSliderWithLabel(
				content,
				st::settingsScale,
				st::settingsScaleLabel,
				st::normalFont->spacew * 2,
				st::settingsScaleLabel.style.font->width("100%"),
				true);
			content->add(std::move(opacity.widget), st::settingsBigScalePadding);
			opacity.slider->setAccessibleName(opacityTitle);
			const auto updateOpacityLabel = [label = opacity.label](int value) {
				label->setText(QString::number(value) + u"%"_q);
			};
			updateOpacityLabel(options->current().opacity);
			opacity.slider->setPseudoDiscrete(
				31,
				[](int index) { return index + 70; },
				options->current().opacity,
				updateOpacityLabel,
				[=](int value) {
					updateOpacityLabel(value);
					change([=](ArchiveOptions &settings) { settings.opacity = value; });
				});
		} else if constexpr (page == Page::Media) {
			builder.addSubsectionTitle(rpl::single(Label(u"Save to archive"_q, u"Сохранять в архив"_q)));
			const auto labels = MediaLabels();
			for (auto i = 0; i != kMediaCount; ++i) {
				const auto bit = quint32(1) << i;
				Toggle(builder, labels[i], (options->current().mediaTypes & bit) != 0,
					[=](bool value) {
						change([=](ArchiveOptions &settings) {
							settings.mediaTypes = value
								? (settings.mediaTypes | bit) : (settings.mediaTypes & ~bit);
						});
					});
			}
			builder.addDivider();
			builder.addSubsectionTitle(rpl::single(Label(
				u"Maximum size per file"_q, u"Максимальный размер файла"_q)));
			const auto mib = Label(u" MiB"_q, u" МиБ"_q);
			Number(builder, Label(u"Personal chats"_q, u"Личные чаты"_q), mib,
				&ArchiveOptions::privateMiB, 1, 10, *options, change);
			Number(builder, Label(u"Groups and channels"_q, u"Группы и каналы"_q), mib,
				&ArchiveOptions::groupMiB, 1, 5, *options, change);
		} else {
			const auto mib = Label(u" MiB"_q, u" МиБ"_q);
			const auto usage = content->lifetime().make_state<rpl::variable<QString>>();
			const auto refresh = [=, &archive] {
				const auto sizes = archive.mediaSizes();
				const auto format = [=](qint64 bytes) {
					return QString::number(bytes / (1024. * 1024.), 'f', 1) + mib;
				};
				*usage = Label(u"Database: %1\nMedia: %2"_q, u"База сообщений: %1\nМедиа: %2"_q)
					.arg(format(archive.size()), format(sizes[0] + sizes[1] + sizes[2] + sizes[3]));
			};
			refresh();
			builder.addDividerText(usage->value());
			builder.addSubsectionTitle(rpl::single(Label(u"Limits"_q, u"Лимиты"_q)));
			Number(builder, Label(u"Message database"_q, u"База сообщений"_q), mib,
				&ArchiveOptions::messageMiB, 16, 1024, *options, change);
			Number(builder, Label(u"Saved media"_q, u"Сохранённые медиа"_q), mib,
				&ArchiveOptions::mediaMiB, 0, 8192, *options, change);
			Number(builder, Label(u"Retention (days)"_q, u"Срок хранения (дней)"_q), {},
				&ArchiveOptions::days, 1, 365, *options, change);
			builder.addDivider();
			builder.addSubsectionTitle(rpl::single(Label(u"Clear archive"_q, u"Очистка архива"_q)));
			ClearButton(builder, {}, Label(u"Clear text"_q, u"Очистить текст"_q),
				false, {}, refresh);
			ClearButton(builder, {}, Label(u"Clear all media"_q, u"Очистить все медиа"_q),
				true, {}, refresh);
			const auto actions = std::array{
				Label(u"Clear photos"_q, u"Очистить фото"_q),
				Label(u"Clear videos"_q, u"Очистить видео"_q),
				Label(u"Clear video circles"_q, u"Очистить кружки"_q),
				Label(u"Clear voice messages"_q, u"Очистить голосовые"_q),
			};
			for (auto i = 0; i != kMediaCount; ++i) {
				ClearButton(builder, {}, actions[i], true, Media(i + 1), refresh);
			}
			options->changes() | rpl::on_next(refresh, content->lifetime());
		}
		builder.addSkip();
		Ui::ResizeFitChild(this, content);
		this->setNavigationAnchor(content);
	}

	rpl::producer<QString> title() override {
		return rpl::single(PageTitle(page));
	}
};

Type PageId(Page page) {
	switch (page) {
	case Page::Main: return YodagramSection<Page::Main>::Id();
	case Page::Appearance: return YodagramSection<Page::Appearance>::Id();
	case Page::Media: return YodagramSection<Page::Media>::Id();
	case Page::Storage: return YodagramSection<Page::Storage>::Id();
	}
	Unexpected("Yodagram settings page");
}

} // namespace

Type YodagramId() {
	return PageId(Page::Main);
}

void ShowYodagramSettings(
		not_null<Window::SessionController*> controller,
		PeerId peer) {
	if (!peer) {
		controller->showSettings(YodagramId());
		return;
	}
	controller->show(Box([=](not_null<Ui::GenericBox*> box) {
		box->setTitle(rpl::single(u"Yodagram"_q));
		const auto content = box->addRow(
			object_ptr<Ui::VerticalLayout>(box), QMargins());
		auto builder = SectionBuilder(Builder::WidgetContext{
			.container = content,
			.controller = controller,
		});
		auto &session = controller->session();
		auto &archive = session.local().yodagram();
		const auto initial = archive.chatOptions(peer);
		const auto toggle = [&](QString label, bool ChatOptions::*field) {
			Toggle(builder, std::move(label), initial.*field, [=, &archive, &session](bool value) {
				auto options = archive.chatOptions(peer);
				options.*field = value;
				archive.setChatOptions(peer, options);
				session.data().histories().refreshYodagramViews();
			});
		};
		toggle(Label(u"Archive this chat"_q, u"Сохранять в этом чате"_q), &ChatOptions::capture);
		toggle(Label(u"Show deleted messages"_q, u"Показывать удалённые"_q), &ChatOptions::show);
		toggle(Label(u"Download small attachments in advance"_q, u"Загружать небольшие файлы заранее"_q),
			&ChatOptions::prefetch);
		builder.addDivider();
		builder.addButton({
			.title = rpl::single(Label(u"Recently deleted"_q, u"Недавно удалённые"_q)),
			.st = &st::settingsButtonNoIcon,
			.onClick = [=] { ShowArchived(controller, peer, {}); },
		});
		builder.addButton({
			.title = rpl::single(Label(u"Search deleted messages"_q, u"Поиск по удалённым"_q)),
			.st = &st::settingsButtonNoIcon,
			.onClick = [=] {
				const auto weak = base::make_weak(content);
				EditValue(controller, Label(u"Search archive"_q, u"Поиск по архиву"_q),
					tr::lng_dlg_filter(tr::now), {}, [=](QString query) {
						if (!weak) {
							return false;
						}
						ShowArchived(controller, peer, query);
						return true;
					});
			},
		});
		builder.addDivider();
		ClearButton(builder, peer, Label(u"Clear saved text"_q, u"Очистить сохранённый текст"_q),
			false, {}, [] {});
		ClearButton(builder, peer, Label(u"Clear saved media"_q, u"Очистить сохранённые медиа"_q),
			true, {}, [] {});
		box->addButton(tr::lng_box_ok(), [=] { box->closeBox(); });
	}));
}

} // namespace Settings
