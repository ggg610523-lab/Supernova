#include "i18n.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

namespace wm {
namespace i18n {
namespace {

// Columns are ordered to match the Lang enum after English. Any language added
// here needs a column in every entry below; the static_assert keeps the two in
// step so a missing translation cannot silently shift the others.
struct Entry {
    const char* en;
    const char* es;
    const char* fr;
    const char* de;
    const char* pt;
    const char* ru;
};

constexpr int kColumns = 5;

const Entry kEntries[] = {
    // ---- shell / Settings chrome
    {"Settings", "Configuración", "Paramètres", "Einstellungen", "Configurações", "Настройки"},
    {"Done", "Hecho", "Terminé", "Fertig", "Concluído", "Готово"},
    {"Appearance", "Apariencia", "Apparence", "Darstellung", "Aparência", "Внешний вид"},
    {"Glass", "Cristal", "Verre", "Glas", "Vidro", "Стекло"},
    {"System", "Sistema", "Système", "System", "Sistema", "Система"},
    {"Desktop", "Escritorio", "Bureau", "Desktop", "Área de trabalho", "Рабочий стол"},

    // ---- Settings > Appearance
    {"Light mode", "Modo claro", "Mode clair", "Heller Modus", "Modo claro", "Светлая тема"},
    {"Use the light Fluent palette", "Usar la paleta Fluent clara",
     "Utiliser la palette Fluent claire", "Helle Fluent-Palette verwenden",
     "Usar a paleta Fluent clara", "Использовать светлую палитру Fluent"},
    {"Night light", "Luz nocturna", "Lumière nocturne", "Nachtlicht", "Luz noturna",
     "Ночной свет"},
    {"Warm the screen in the evening", "Calienta la pantalla por la noche",
     "Réchauffe l'écran le soir", "Bildschirm abends wärmer machen",
     "Aquece a tela à noite", "Тёплый экран вечером"},
    {"Liquid glass", "Cristal líquido", "Verre liquide", "Flüssigglas", "Vidro líquido",
     "Жидкое стекло"},
    {"Refractive glass on the taskbar and widgets",
     "Cristal refractivo en la barra de tareas y los widgets",
     "Verre réfractif sur la barre des tâches et les widgets",
     "Brechendes Glas für Taskleiste und Widgets",
     "Vidro refrativo na barra de tarefas e nos widgets",
     "Преломляющее стекло для панели задач и виджетов"},
    {"Language", "Idioma", "Langue", "Sprache", "Idioma", "Язык"},
    {"Choose the language of the shell", "Elige el idioma del escritorio",
     "Choisissez la langue du bureau", "Sprache der Shell wählen",
     "Escolha o idioma do shell", "Выберите язык оболочки"},
    {"Wallpaper", "Fondo de pantalla", "Fond d'écran", "Hintergrund", "Papel de parede", "Обои"},
    {"Bundled wallpaper", "Fondo incluido", "Fond d'écran fourni",
     "Mitgelieferter Hintergrund", "Papel de parede incluído", "Встроенные обои"},
    {"Current: %s", "Actual: %s", "Actuel : %s", "Aktuell: %s", "Atual: %s",
     "Текущие: %s"},

    // ---- Settings > Glass
    {"Blur amount", "Desenfoque", "Flou", "Unschärfe", "Desfoque", "Размытие"},
    {"Background blur strength", "Intensidad del desenfoque de fondo",
     "Intensité du flou d'arrière-plan", "Stärke der Hintergrundunschärfe",
     "Intensidade do desfoque de fundo", "Сила размытия фона"},
    {"Refraction", "Refracción", "Réfraction", "Brechung", "Refração", "Преломление"},
    {"How much the glass bends light", "Cuánto desvía la luz el cristal",
     "Déformation de la lumière par le verre", "Wie stark das Glas Licht bricht",
     "Quanto o vidro desvia a luz", "Насколько стекло преломляет свет"},
    {"Chromatic aberration", "Aberración cromática", "Aberration chromatique",
     "Chromatische Aberration", "Aberração cromática", "Хроматическая аберрация"},
    {"Colour fringing at the edges", "Franjas de color en los bordes",
     "Franges colorées sur les bords", "Farbsäume an den Rändern",
     "Franjas de cor nas bordas", "Цветные каймы по краям"},
    {"Edge highlight", "Brillo del borde", "Reflet des bords", "Randglanz", "Brilho da borda",
     "Подсветка кромки"},
    {"Inner rim lighting", "Iluminación interior del borde",
     "Éclairage du rebord intérieur", "Innenbeleuchtung am Rand",
     "Iluminação interna da borda", "Подсветка внутреннего края"},
    {"Specular", "Especular", "Spéculaire", "Glanzlicht", "Especular", "Зеркальный блик"},
    {"Highlight intensity", "Intensidad del brillo", "Intensité du reflet",
     "Intensität des Glanzlichts", "Intensidade do brilho", "Интенсивность блика"},
    {"Fresnel", "Fresnel", "Fresnel", "Fresnel", "Fresnel", "Френель"},
    {"Grazing-angle reflection", "Reflejo en ángulos rasantes",
     "Reflet en incidence rasante", "Reflexion im flachen Winkel",
     "Reflexo em ângulo rasante", "Отражение под скользящим углом"},
    {"Bevel depth", "Profundidad del bisel", "Profondeur du biseau", "Tiefe der Fase",
     "Profundidade do bisel", "Глубина фаски"},
    {"Curvature of the glass edge", "Curvatura del borde del cristal",
     "Courbure du bord du verre", "Krümmung der Glaskante",
     "Curvatura da borda do vidro", "Кривизна края стекла"},
    {"Brightness", "Brillo", "Luminosité", "Helligkeit", "Brilho", "Яркость"},
    {"Overall glass brightness", "Brillo general del cristal",
     "Luminosité globale du verre", "Gesamthelligkeit des Glases",
     "Brilho geral do vidro", "Общая яркость стекла"},
    {"Saturation", "Saturación", "Saturation", "Sättigung", "Saturação", "Насыщенность"},
    {"Colour saturation", "Saturación del color", "Saturation des couleurs",
     "Farbsättigung", "Saturação de cor", "Насыщенность цвета"},
    {"Shadow opacity", "Opacidad de la sombra", "Opacité de l'ombre", "Schattenstärke",
     "Opacidade da sombra", "Прозрачность тени"},
    {"Glass drop shadow", "Sombra del cristal", "Ombre portée du verre", "Glasschatten",
     "Sombra do vidro", "Тень стекла"},

    // ---- Settings > System
    {"Tablet mode", "Modo tableta", "Mode tablette", "Tablet-Modus", "Modo tablet",
     "Режим планшета"},
    {"Switch to the touch-first home screen", "Cambia a la pantalla táctil",
     "Passer à l'écran d'accueil tactile", "Zum touch-optimierten Startbildschirm wechseln",
     "Mudar para a tela inicial tátil", "Перейти на сенсорный рабочий стол"},
    {"Do not disturb", "No molestar", "Ne pas déranger", "Nicht stören", "Não perturbe",
     "Не беспокоить"},
    {"Silence notifications", "Silencia las notificaciones", "Couper les notifications",
     "Benachrichtigungen stummschalten", "Silenciar notificações", "Отключить уведомления"},
    {"Prevent icon overlap", "Evitar superposición de iconos",
     "Empêcher le chevauchement des icônes", "Symbolüberlappung verhindern",
     "Evitar sobreposição de ícones", "Не допускать наложения значков"},
    {"Keep icons out of a widget's way", "Mantén los iconos lejos de los widgets",
     "Garder les icônes à l'écart des widgets", "Symbole aus dem Weg von Widgets halten",
     "Manter os ícones longe dos widgets", "Держать значки в стороне от виджетов"},
    {"Lock screen", "Bloquear pantalla", "Verrouiller l'écran", "Bildschirm sperren",
     "Bloquear tela", "Заблокировать экран"},
    {"Lock the session now", "Bloquea la sesión ahora", "Verrouiller la session maintenant",
     "Sitzung jetzt sperren", "Bloquear a sessão agora", "Заблокировать сеанс"},
    {"Screenshot", "Captura de pantalla", "Capture d'écran", "Bildschirmfoto",
     "Captura de tela", "Снимок экрана"},
    {"Capture the whole display", "Captura toda la pantalla", "Capturer tout l'écran",
     "Gesamten Bildschirm aufnehmen", "Capturar a tela inteira", "Снять весь экран"},
    {"Supernova Shell", "Supernova Shell", "Supernova Shell", "Supernova Shell",
     "Supernova Shell", "Supernova Shell"},
    {"Display", "Pantalla", "Affichage", "Anzeige", "Tela", "Экран"},
    {"Session", "Sesión", "Session", "Sitzung", "Sessão", "Сеанс"},
    {"X11 · tablet home", "X11 · inicio de tableta", "X11 · accueil tablette",
     "X11 · Tablet-Start", "X11 · início tablet", "X11 · планшет"},
    {"X11 · desktop", "X11 · escritorio", "X11 · bureau", "X11 · Desktop", "X11 · desktop",
     "X11 · рабочий стол"},

    // ---- Control Centre
    {"No media", "Sin reproducción", "Aucun média", "Keine Wiedergabe", "Sem mídia", "Нет медиа"},
    {"Not playing", "En pausa", "En pause", "Wiedergabe pausiert", "Pausado", "Пауза"},
    {"Show desktop", "Mostrar escritorio", "Afficher le bureau", "Desktop anzeigen",
     "Mostrar área de trabalho", "Показать рабочий стол"},

    // ---- Start menu / desktop
    {"Search", "Buscar", "Rechercher", "Suchen", "Pesquisar", "Поиск"},
    {"No apps match “%s”", "No hay apps para «%s»", "Aucune application pour « %s »",
     "Keine App passt zu „%s“", "Nenhum app corresponde a “%s”", "Нет приложений по запросу «%s»"},
    {"Good morning", "Buenos días", "Bonjour", "Guten Morgen", "Bom dia", "Доброе утро"},
    {"Good afternoon", "Buenas tardes", "Bon après-midi", "Guten Tag", "Boa tarde", "Добрый день"},
    {"Good evening", "Buenas noches", "Bonsoir", "Guten Abend", "Boa noite", "Добрый вечер"},
    {"Good night", "Buenas noches", "Bonne nuit", "Gute Nacht", "Boa noite", "Доброй ночи"},
    {"No recent apps", "No hay apps recientes", "Aucune application récente",
     "Keine zuletzt verwendeten Apps", "Nenhum app recente", "Нет недавних приложений"},
    {"Recent files", "Archivos recientes", "Fichiers récents", "Zuletzt verwendete Dateien",
     "Arquivos recentes", "Недавние файлы"},
    {"Sleep", "Suspender", "Veille", "Ruhezustand", "Suspender", "Сон"},
    {"Log out", "Cerrar sesión", "Se déconnecter", "Abmelden", "Sair", "Выйти"},
    {"Restart", "Reiniciar", "Redémarrer", "Neu starten", "Reiniciar", "Перезагрузить"},
    {"Power", "Apagar", "Éteindre", "Ausschalten", "Desligar", "Выключить"},
    {"Release Alt to switch", "Suelta Alt para cambiar", "Relâchez Alt pour changer",
     "Alt loslassen zum Wechseln", "Solte Alt para alternar", "Отпустите Alt для переключения"},
    {"No open windows", "No hay ventanas abiertas", "Aucune fenêtre ouverte",
     "Keine offenen Fenster", "Nenhuma janela aberta", "Нет открытых окон"},
    {"Task view", "Vista de tareas", "Vue des tâches", "Aufgabenansicht", "Visão de tarefas",
     "Обзор задач"},
    {"Delete this folder?", "¿Eliminar esta carpeta?", "Supprimer ce dossier ?",
     "Diesen Ordner löschen?", "Excluir esta pasta?", "Удалить эту папку?"},
    {"Delete selected items?", "¿Eliminar los elementos seleccionados?",
     "Supprimer les éléments sélectionnés ?", "Ausgewählte Elemente löschen?",
     "Excluir os itens selecionados?", "Удалить выбранные элементы?"},
    {"Folders lose everything inside them. This cannot be undone.",
     "Las carpetas pierden todo su contenido. No se puede deshacer.",
     "Les dossiers perdent tout leur contenu. Cette action est irréversible.",
     "Ordner verlieren all ihren Inhalt. Das lässt sich nicht rückgängig machen.",
     "As pastas perdem todo o conteúdo. Isso não pode ser desfeito.",
     "Папки лишатся всего содержимого. Отменить это нельзя."},
    {"Delete this app?", "¿Eliminar esta aplicación?", "Supprimer cette application ?",
     "Diese App löschen?", "Excluir este aplicativo?", "Удалить это приложение?"},
    {"This app will be removed. This cannot be undone.",
     "Esta aplicación se eliminará y no se puede deshacer.",
     "Cette application sera supprimée et cette action est irréversible.",
     "Diese App wird entfernt. Das lässt sich nicht rückgängig machen.",
     "Este aplicativo será removido e isso não pode ser desfeito.",
     "Это приложение будет удалено. Отменить это нельзя."},
    {"Everything inside it goes too, and this cannot be undone.",
     "También se eliminará todo su contenido y no se puede deshacer.",
     "Tout son contenu sera supprimé et cette action est irréversible.",
     "Der gesamte Inhalt wird ebenfalls gelöscht. Das lässt sich nicht rückgängig machen.",
     "Tudo dentro dela também será excluído, e isso não pode ser desfeito.",
     "Всё содержимое тоже будет удалено. Отменить это нельзя."},
    {"Cancel", "Cancelar", "Annuler", "Abbrechen", "Cancelar", "Отмена"},
    {"Delete", "Eliminar", "Supprimer", "Löschen", "Excluir", "Удалить"},

    // ---- taskbar / window / desktop menus
    {"Unpin from taskbar", "Desanclar de la barra de tareas",
     "Détacher de la barre des tâches", "Von Taskleiste lösen",
     "Desafixar da barra de tarefas", "Открепить от панели задач"},
    {"Pin to taskbar", "Anclar a la barra de tareas", "Épingler à la barre des tâches",
     "An Taskleiste anheften", "Fixar na barra de tarefas", "Закрепить на панели задач"},
    {"Restore", "Restaurar", "Restaurer", "Wiederherstellen", "Restaurar", "Восстановить"},
    {"Maximize", "Maximizar", "Agrandir", "Maximieren", "Maximizar", "Развернуть"},
    {"Minimize", "Minimizar", "Réduire", "Minimieren", "Minimizar", "Свернуть"},
    {"Exit full screen", "Salir de pantalla completa", "Quitter le plein écran",
     "Vollbild beenden", "Sair da tela cheia", "Выйти из полноэкранного режима"},
    {"Full screen", "Pantalla completa", "Plein écran", "Vollbild", "Tela cheia",
     "Полный экран"},
    {"Snap left", "Ajustar a la izquierda", "Ancrer à gauche", "Links andocken",
     "Encaixar à esquerda", "Прикрепить влево"},
    {"Snap right", "Ajustar a la derecha", "Ancrer à droite", "Rechts andocken",
     "Encaixar à direita", "Прикрепить вправо"},
    {"Close", "Cerrar", "Fermer", "Schließen", "Fechar", "Закрыть"},
    {"Remove App", "Quitar app", "Retirer l'application", "App entfernen", "Remover app",
     "Удалить приложение"},
    {"Rename Widget", "Cambiar nombre del widget", "Renommer le widget",
     "Widget umbenennen", "Renomear widget", "Переименовать виджет"},
    {"Remove Widget", "Quitar widget", "Retirer le widget", "Widget entfernen",
     "Remover widget", "Удалить виджет"},
    {"Rename Folder", "Cambiar nombre de carpeta", "Renommer le dossier",
     "Ordner umbenennen", "Renomear pasta", "Переименовать папку"},
    {"Delete Folder", "Eliminar carpeta", "Supprimer le dossier", "Ordner löschen",
     "Excluir pasta", "Удалить папку"},
    {"New Folder", "Nueva carpeta", "Nouveau dossier", "Neuer Ordner", "Nova pasta",
     "Новая папка"},
    {"Sort Desktop", "Ordenar escritorio", "Trier le bureau", "Desktop sortieren",
     "Organizar área de trabalho", "Упорядочить рабочий стол"},
    {"Add Clock Widget", "Añadir widget de reloj", "Ajouter un widget horloge",
     "Uhr-Widget hinzufügen", "Adicionar widget de relógio", "Добавить виджет часов"},
    {"Add Battery Widget", "Añadir widget de batería", "Ajouter un widget batterie",
     "Akku-Widget hinzufügen", "Adicionar widget de bateria", "Добавить виджет батареи"},
    {"Add Calendar Widget", "Añadir widget de calendario", "Ajouter un widget calendrier",
     "Kalender-Widget hinzufügen", "Adicionar widget de calendário",
     "Добавить виджет календаря"},
    {"Add Weather Widget", "Añadir widget del tiempo", "Ajouter un widget météo",
     "Wetter-Widget hinzufügen", "Adicionar widget de clima", "Добавить виджет погоды"},
    {"Add Digital Clock Widget", "Añadir reloj digital", "Ajouter une horloge numérique",
     "Digitaluhr-Widget hinzufügen", "Adicionar relógio digital",
     "Добавить цифровые часы"},
    {"Add Smart Apps Widget", "Añadir widget de apps inteligentes",
     "Ajouter un widget d'applications intelligentes", "Smart-Apps-Widget hinzufügen",
     "Adicionar widget de apps inteligentes", "Добавить виджет умных приложений"},
    {"Prevent Overlap: On", "Evitar superposición: Sí", "Chevauchement : activé",
     "Überlappung verhindern: Ein", "Evitar sobreposição: ativado", "Без наложения: вкл."},
    {"Prevent Overlap: Off", "Evitar superposición: No", "Chevauchement : désactivé",
     "Überlappung verhindern: Aus", "Evitar sobreposição: desativado", "Без наложения: выкл."},

    // ---- tablet home screen
    {"Open", "Abrir", "Ouvrir", "Öffnen", "Abrir", "Открыть"},
    {"Remove from Dock", "Quitar del dock", "Retirer du dock", "Aus dem Dock entfernen",
     "Remover da dock", "Убрать из дока"},
    {"Add to Dock", "Añadir al dock", "Ajouter au dock", "Zum Dock hinzufügen",
     "Adicionar à dock", "Добавить в док"},
    {"Remove from Home Screen", "Quitar de la pantalla de inicio",
     "Retirer de l'écran d'accueil", "Vom Startbildschirm entfernen",
     "Remover da tela inicial", "Убрать с главного экрана"},
    {"No other apps found", "No se encontraron otras apps",
     "Aucune autre application trouvée", "Keine weiteren Apps gefunden",
     "Nenhum outro app encontrado", "Других приложений нет"},
    {"Dock is full", "El dock está lleno", "Le dock est plein", "Dock ist voll",
     "A dock está cheia", "Док заполнен"},
    {"Clock", "Reloj", "Horloge", "Uhr", "Relógio", "Часы"},
    {"Battery", "Batería", "Batterie", "Akku", "Bateria", "Батарея"},
    {"Calendar", "Calendario", "Calendrier", "Kalender", "Calendário", "Календарь"},
    {"Weather", "Tiempo", "Météo", "Wetter", "Clima", "Погода"},
    {"Digital clock", "Reloj digital", "Horloge numérique", "Digitaluhr", "Relógio digital",
     "Цифровые часы"},
    {"Widget", "Widget", "Widget", "Widget", "Widget", "Виджет"},
    {"Widgets", "Widgets", "Widgets", "Widgets", "Widgets", "Виджеты"},
    {"Folder", "Carpeta", "Dossier", "Ordner", "Pasta", "Папка"},
    {"Return to save, Escape to cancel", "Intro para guardar, Esc para cancelar",
     "Entrée pour valider, Échap pour annuler", "Eingabe speichert, Esc bricht ab",
     "Enter para salvar, Esc para cancelar", "Enter — сохранить, Esc — отмена"},
    {"Tablet Mode", "Modo tableta", "Mode tablette", "Tablet-Modus", "Modo tablet",
     "Режим планшета"},
    {"Desktop Mode", "Modo escritorio", "Mode bureau", "Desktop-Modus", "Modo desktop",
     "Режим рабочего стола"},
    {"Touch-friendly home screen", "Pantalla de inicio táctil",
     "Écran d'accueil tactile", "Touch-optimierter Startbildschirm",
     "Tela inicial tátil", "Сенсорный рабочий стол"},
    {"Back to the desktop", "Volver al escritorio", "Retour au bureau", "Zurück zum Desktop",
     "Voltar ao desktop", "Назад к рабочему столу"},
    {"Search apps", "Buscar apps", "Rechercher des applications", "Apps suchen",
     "Pesquisar apps", "Поиск приложений"},
    {"No apps found", "No se encontraron apps", "Aucune application trouvée",
     "Keine Apps gefunden", "Nenhum app encontrado", "Приложения не найдены"},
    {"Try a different name", "Prueba con otro nombre", "Essayez un autre nom",
     "Versuche einen anderen Namen", "Tente outro nome", "Попробуйте другое имя"},
    {"No open apps", "No hay apps abiertas", "Aucune application ouverte",
     "Keine offenen Apps", "Nenhum app aberto", "Нет открытых приложений"},

    // ---- lock / login screen
    {"PAM support is unavailable", "La compatibilidad con PAM no está disponible",
     "La prise en charge de PAM est indisponible", "PAM-Unterstützung ist nicht verfügbar",
     "O suporte a PAM não está disponível", "Поддержка PAM недоступна"},
    {"Enter your password", "Introduce tu contraseña", "Saisissez votre mot de passe",
     "Passwort eingeben", "Digite sua senha", "Введите пароль"},
    {"No user selected", "No hay usuario seleccionado", "Aucun utilisateur sélectionné",
     "Kein Benutzer ausgewählt", "Nenhum usuário selecionado", "Пользователь не выбран"},
    {"Incorrect password", "Contraseña incorrecta", "Mot de passe incorrect",
     "Falsches Passwort", "Senha incorreta", "Неверный пароль"},
    {"User", "Usuario", "Utilisateur", "Benutzer", "Usuário", "Пользователь"},
    {"Enter Password", "Introduce la contraseña", "Saisir le mot de passe",
     "Passwort eingeben", "Digite a senha", "Введите пароль"},
    {"Enter Passcode", "Introduce el código", "Saisir le code", "Code eingeben",
     "Digite o código", "Введите код"},
    {"Password", "Contraseña", "Mot de passe", "Passwort", "Senha", "Пароль"},
    {"Use PIN keypad", "Usar teclado PIN", "Utiliser le clavier PIN",
     "PIN-Tastatur verwenden", "Usar teclado PIN", "Использовать PIN-клавиатуру"},
    {"Shut Down", "Apagar", "Éteindre", "Ausschalten", "Desligar", "Выключить"},

    // ---- shell launchers
    {"Legacy Settings", "Configuración clásica", "Paramètres classiques",
     "Klassische Einstellungen", "Configurações clássicas", "Классические настройки"},
};

static_assert(sizeof(kEntries) / sizeof(kEntries[0]) > 0, "the string table is empty");

// Chinese lives in its own table: its script needs no new column in every row
// above, and a missing key falls back to English just like an empty column.
struct ZhEntry {
    const char* en;
    const char* zh;
};

const ZhEntry kZhEntries[] = {
    // ---- shell / Settings chrome
    {"Settings", "设置"},
    {"Done", "完成"},
    {"Appearance", "外观"},
    {"Glass", "玻璃"},
    {"System", "系统"},
    {"Desktop", "桌面"},

    // ---- Settings > Appearance
    {"Light mode", "浅色模式"},
    {"Use the light Fluent palette", "使用浅色 Fluent 配色"},
    {"Night light", "夜灯"},
    {"Warm the screen in the evening", "晚上让屏幕变暖"},
    {"Liquid glass", "液态玻璃"},
    {"Refractive glass on the taskbar and widgets", "任务栏和小组件上的折射玻璃"},
    {"Language", "语言"},
    {"Choose the language of the shell", "选择桌面语言"},
    {"Wallpaper", "壁纸"},
    {"Bundled wallpaper", "内置壁纸"},
    {"Current: %s", "当前：%s"},

    // ---- Settings > Glass
    {"Blur amount", "模糊程度"},
    {"Background blur strength", "背景模糊强度"},
    {"Refraction", "折射"},
    {"How much the glass bends light", "玻璃对光线的偏折程度"},
    {"Chromatic aberration", "色差"},
    {"Colour fringing at the edges", "边缘的彩色条纹"},
    {"Edge highlight", "边缘高光"},
    {"Inner rim lighting", "内侧边框照明"},
    {"Specular", "镜面反射"},
    {"Highlight intensity", "高光强度"},
    {"Fresnel", "菲涅尔"},
    {"Grazing-angle reflection", "掠射角反射"},
    {"Bevel depth", "斜面深度"},
    {"Curvature of the glass edge", "玻璃边缘的曲率"},
    {"Brightness", "亮度"},
    {"Overall glass brightness", "玻璃整体亮度"},
    {"Saturation", "饱和度"},
    {"Colour saturation", "色彩饱和度"},
    {"Shadow opacity", "阴影不透明度"},
    {"Glass drop shadow", "玻璃投影"},

    // ---- Settings > System
    {"Tablet mode", "平板模式"},
    {"Switch to the touch-first home screen", "切换到触控优先的主屏幕"},
    {"Do not disturb", "勿扰模式"},
    {"Silence notifications", "静音通知"},
    {"Prevent icon overlap", "防止图标重叠"},
    {"Keep icons out of a widget's way", "让图标避开小组件"},
    {"Lock screen", "锁屏"},
    {"Lock the session now", "立即锁定会话"},
    {"Screenshot", "截图"},
    {"Capture the whole display", "截取整个屏幕"},
    {"Supernova Shell", "Supernova Shell"},
    {"Display", "显示"},
    {"Session", "会话"},
    {"X11 · tablet home", "X11 · 平板主页"},
    {"X11 · desktop", "X11 · 桌面"},

    // ---- Control Centre
    {"No media", "无媒体"},
    {"Not playing", "未播放"},
    {"Show desktop", "显示桌面"},

    // ---- Start menu / desktop
    {"Search", "搜索"},
    {"No apps match “%s”", "没有匹配“%s”的应用"},
    {"Good morning", "早上好"},
    {"Good afternoon", "下午好"},
    {"Good evening", "晚上好"},
    {"Good night", "晚安"},
    {"No recent apps", "没有最近使用的应用"},
    {"Recent files", "最近的文件"},
    {"Sleep", "睡眠"},
    {"Log out", "注销"},
    {"Restart", "重启"},
    {"Power", "关机"},
    {"Release Alt to switch", "松开 Alt 切换"},
    {"No open windows", "没有打开的窗口"},
    {"Task view", "任务视图"},
    {"Delete this folder?", "删除此文件夹？"},
    {"Delete selected items?", "删除所选项目？"},
    {"Folders lose everything inside them. This cannot be undone.",
     "文件夹内的所有内容也会被删除，且无法撤销。"},
    {"Delete this app?", "删除此应用？"},
    {"This app will be removed. This cannot be undone.", "此应用将被移除，且无法撤销。"},
    {"Everything inside it goes too, and this cannot be undone.",
     "其中的所有内容也会被删除，且无法撤销。"},
    {"Cancel", "取消"},
    {"Delete", "删除"},

    // ---- taskbar / window / desktop menus
    {"Unpin from taskbar", "从任务栏取消固定"},
    {"Pin to taskbar", "固定到任务栏"},
    {"Restore", "还原"},
    {"Maximize", "最大化"},
    {"Minimize", "最小化"},
    {"Exit full screen", "退出全屏"},
    {"Full screen", "全屏"},
    {"Snap left", "向左贴靠"},
    {"Snap right", "向右贴靠"},
    {"Close", "关闭"},
    {"Remove App", "移除应用"},
    {"Rename Widget", "重命名小组件"},
    {"Remove Widget", "移除小组件"},
    {"Rename Folder", "重命名文件夹"},
    {"Delete Folder", "删除文件夹"},
    {"New Folder", "新建文件夹"},
    {"Sort Desktop", "整理桌面"},
    {"Add Clock Widget", "添加时钟小组件"},
    {"Add Battery Widget", "添加电池小组件"},
    {"Add Calendar Widget", "添加日历小组件"},
    {"Add Weather Widget", "添加天气小组件"},
    {"Add Digital Clock Widget", "添加数字时钟小组件"},
    {"Add Smart Apps Widget", "添加智能应用小组件"},
    {"Prevent Overlap: On", "防止重叠：开"},
    {"Prevent Overlap: Off", "防止重叠：关"},

    // ---- tablet home screen
    {"Open", "打开"},
    {"Remove from Dock", "从程序坞移除"},
    {"Add to Dock", "添加到程序坞"},
    {"Remove from Home Screen", "从主屏幕移除"},
    {"No other apps found", "未找到其他应用"},
    {"Dock is full", "程序坞已满"},
    {"Clock", "时钟"},
    {"Battery", "电池"},
    {"Calendar", "日历"},
    {"Weather", "天气"},
    {"Digital clock", "数字时钟"},
    {"Widget", "小组件"},
    {"Widgets", "小组件"},
    {"Folder", "文件夹"},
    {"Return to save, Escape to cancel", "回车保存，Esc 取消"},
    {"Tablet Mode", "平板模式"},
    {"Desktop Mode", "桌面模式"},
    {"Touch-friendly home screen", "触控友好的主屏幕"},
    {"Back to the desktop", "返回桌面"},
    {"Search apps", "搜索应用"},
    {"No apps found", "未找到应用"},
    {"Try a different name", "试试其他名称"},
    {"No open apps", "没有打开的应用"},

    // ---- lock / login screen
    {"PAM support is unavailable", "不支持 PAM"},
    {"Enter your password", "输入密码"},
    {"No user selected", "未选择用户"},
    {"Incorrect password", "密码错误"},
    {"User", "用户"},
    {"Enter Password", "输入密码"},
    {"Enter Passcode", "输入解锁密码"},
    {"Password", "密码"},
    {"Use PIN keypad", "使用 PIN 键盘"},
    {"Shut Down", "关机"},

    // ---- shell launchers
    {"Legacy Settings", "经典设置"},
};

static_assert(sizeof(kZhEntries) / sizeof(kZhEntries[0]) > 0, "the Chinese table is empty");

Lang g_current = Lang::English;

// The locale may be "de_DE.UTF-8" or "de_AT@euro"; the language is the part
// before the first separator.
Lang fromLocaleString(const char* value) {
    if (!value || !value[0]) return Lang::English;
    std::string tag(value);
    const size_t cut = tag.find_first_of("_-.@");
    if (cut != std::string::npos) tag.resize(cut);
    return fromCode(tag);
}

// $XDG_CONFIG_HOME/win11wm/<leaf>, else $HOME/.config/win11wm/<leaf>.
std::string configFile(const char* leaf) {
    std::string base;
    if (const char* env = std::getenv("XDG_CONFIG_HOME"))
        if (env[0] == '/') base = env;
    if (base.empty())
        if (const char* home = std::getenv("HOME"))
            if (home[0] == '/') base = std::string(home) + "/.config";
    if (base.empty()) return {};
    return base + "/win11wm/" + leaf;
}

void makeDirs(const std::string& path) {
    for (size_t i = 1; i <= path.size(); ++i) {
        if (i < path.size() && path[i] != '/') continue;
        const std::string dir = path.substr(0, i);
        if (dir.empty()) continue;
        ::mkdir(dir.c_str(), 0700);
    }
}

}  // namespace

const std::vector<Language>& languages() {
    static const std::vector<Language> list = {
        {Lang::English, "en", "English", "en_US.UTF-8"},
        {Lang::Spanish, "es", "Español", "es_ES.UTF-8"},
        {Lang::French, "fr", "Français", "fr_FR.UTF-8"},
        {Lang::German, "de", "Deutsch", "de_DE.UTF-8"},
        {Lang::Portuguese, "pt", "Português", "pt_BR.UTF-8"},
        {Lang::Russian, "ru", "Русский", "ru_RU.UTF-8"},
        {Lang::Chinese, "zh", "中文（简体）", "zh_CN.UTF-8"},
    };
    return list;
}

Lang current() { return g_current; }

void setCurrent(Lang lang) {
    for (const Language& l : languages()) {
        if (l.lang == lang) {
            g_current = lang;
            applyEnvironment(lang);
            return;
        }
    }
}

void applyEnvironment(Lang lang) {
    const char* tag = locale(lang);
    // LANGUAGE takes the locale list form (zh_CN:zh); gettext and KDE read it
    // first, while Qt/GTK use the LC_MESSAGES value for the same choice.
    std::string base(tag);
    const size_t dot = base.find('.');
    if (dot != std::string::npos) base.resize(dot);
    std::string language = base + ":" + code(lang);
    setenv("LANGUAGE", language.c_str(), 1);
    setenv("LC_MESSAGES", tag, 1);
    setenv("LANG", tag, 1);
    // A session-wide LC_ALL would override everything above, so a language
    // choice made in Settings has to clear it for the next launched app.
    unsetenv("LC_ALL");
}

const char* code(Lang lang) {
    for (const Language& l : languages())
        if (l.lang == lang) return l.code;
    return "en";
}

const char* name(Lang lang) {
    for (const Language& l : languages())
        if (l.lang == lang) return l.name;
    return "English";
}

const char* locale(Lang lang) {
    for (const Language& l : languages())
        if (l.lang == lang) return l.locale;
    return "en_US.UTF-8";
}

Lang fromCode(const std::string& tag) {
    for (const Language& l : languages())
        if (tag == l.code) return l.lang;
    return Lang::English;
}

const char* tr(const char* english) {
    if (!english || !english[0]) return english ? english : "";
    const int column = static_cast<int>(g_current);
    if (column == 0) return english;
    if (g_current == Lang::Chinese) {
        for (const ZhEntry& e : kZhEntries)
            if (std::strcmp(e.en, english) == 0) return e.zh;
        return english;
    }
    for (const Entry& e : kEntries) {
        if (std::strcmp(e.en, english) != 0) continue;
        const char* const row[kColumns] = {e.es, e.fr, e.de, e.pt, e.ru};
        const char* translated = row[column - 1];
        return translated && translated[0] ? translated : english;
    }
    return english;
}

std::string tr(const std::string& english) { return tr(english.c_str()); }

std::string tf(const char* english, ...) {
    const char* format = tr(english);
    if (!format || !format[0]) return {};
    va_list args;
    va_start(args, english);
    va_list copy;
    va_copy(copy, args);
    const int need = std::vsnprintf(nullptr, 0, format, copy);
    va_end(copy);
    std::string out;
    if (need > 0) {
        out.resize(static_cast<size_t>(need));
        std::vsnprintf(&out[0], out.size() + 1, format, args);
    }
    va_end(args);
    return out;
}

Lang loadFromDisk() {
    // A launch-time override (run-ch.sh, or WIN11WM_LANG=fr ./run.sh) wins over
    // both the saved choice and the session locale, and can also force English
    // on a non-English desktop.
    if (const char* forced = std::getenv("WIN11WM_LANG")) {
        if (forced[0]) return fromLocaleString(forced);
    }
    const std::string path = configFile("language");
    if (!path.empty()) {
        std::ifstream in(path);
        std::string tag;
        if (in >> tag && !tag.empty()) return fromCode(tag);
    }
    // No saved choice: follow the session locale so a language=de_DE desktop
    // starts out in German instead of English.
    for (const char* var : {"LC_ALL", "LC_MESSAGES", "LANG"}) {
        const Lang lang = fromLocaleString(std::getenv(var));
        if (lang != Lang::English) return lang;
    }
    return Lang::English;
}

bool saveToDisk(Lang lang) {
    const std::string path = configFile("language");
    if (path.empty()) return false;
    const size_t slash = path.rfind('/');
    if (slash != std::string::npos) makeDirs(path.substr(0, slash));
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) return false;
        out << code(lang) << "\n";
        if (!out) return false;
    }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

}  // namespace i18n
}  // namespace wm
