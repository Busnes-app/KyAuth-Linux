#include "theme.h"

#include "brand.h"

#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>
#include <cmath>

using namespace ky::theme;

namespace {

// ky-ui scripts/check-status-colours.mjs, ported: CIE Lab (D65) and CIEDE2000
// (Sharma, Wu and Dalal 2005, kL = kC = kH = 1).
struct Lab {
    double L, a, b;
};

Lab lab(const QColor &c)
{
    const auto linear = [](int v) {
        const double x = v / 255.0;
        return x <= 0.04045 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4);
    };
    const double r = linear(c.red()), g = linear(c.green()), b = linear(c.blue());
    double xyz[3] = {(0.4124564 * r + 0.3575761 * g + 0.1804375 * b) / 0.95047,
                     0.2126729 * r + 0.7151522 * g + 0.072175 * b,
                     (0.0193339 * r + 0.119192 * g + 0.9503041 * b) / 1.08883};
    for (double &t : xyz)
        t = t > 216.0 / 24389 ? std::cbrt(t) : (24389.0 / 27 * t + 16) / 116;
    return {116 * xyz[1] - 16, 500 * (xyz[0] - xyz[1]), 200 * (xyz[1] - xyz[2])};
}

double ciede2000(const Lab &p, const Lab &q)
{
    const double rad = M_PI / 180;
    const double C = (std::hypot(p.a, p.b) + std::hypot(q.a, q.b)) / 2;
    const double G = 0.5 * (1 - std::sqrt(std::pow(C, 7) / (std::pow(C, 7) + std::pow(25, 7))));
    const double ap1 = p.a * (1 + G), ap2 = q.a * (1 + G);
    const double Cp1 = std::hypot(ap1, p.b), Cp2 = std::hypot(ap2, q.b);
    const auto hue = [rad](double b, double a) { return std::fmod(std::atan2(b, a) / rad + 360, 360); };
    const double hp1 = hue(p.b, ap1), hp2 = hue(q.b, ap2);
    const double dL = q.L - p.L, dC = Cp2 - Cp1;
    double dh = Cp1 * Cp2 == 0 ? 0 : hp2 - hp1;
    if (dh > 180)
        dh -= 360;
    else if (dh < -180)
        dh += 360;
    const double dH = 2 * std::sqrt(Cp1 * Cp2) * std::sin(dh * rad / 2);
    const double Lm = (p.L + q.L) / 2, Cm = (Cp1 + Cp2) / 2;
    double hm = hp1 + hp2;
    if (Cp1 * Cp2 != 0)
        hm = std::abs(hp1 - hp2) > 180 ? (hm + (hm < 360 ? 360 : -360)) / 2 : hm / 2;
    const double T = 1 - 0.17 * std::cos((hm - 30) * rad) + 0.24 * std::cos(2 * hm * rad)
                     + 0.32 * std::cos((3 * hm + 6) * rad) - 0.2 * std::cos((4 * hm - 63) * rad);
    const double SL = 1 + 0.015 * std::pow(Lm - 50, 2) / std::sqrt(20 + std::pow(Lm - 50, 2));
    const double SC = 1 + 0.045 * Cm, SH = 1 + 0.015 * Cm * T;
    const double RT = -2 * std::sqrt(std::pow(Cm, 7) / (std::pow(Cm, 7) + std::pow(25, 7)))
                      * std::sin(60 * std::exp(-std::pow((hm - 275) / 25, 2)) * rad);
    return std::sqrt(std::pow(dL / SL, 2) + std::pow(dC / SC, 2) + std::pow(dH / SH, 2)
                     + RT * (dC / SC) * (dH / SH));
}

double deltaE(const QColor &x, const QColor &y) { return ciede2000(lab(x), lab(y)); }

// The build's own pair, and the other build's, which this one must not offer.
#if KY_BRAND_KROTRI
const QString own = QStringLiteral("heather"), ownName = QStringLiteral("Heather"), other = QStringLiteral("busnes");
const QString ownLightBg = QStringLiteral("#f3f4f7"), ownDarkBg = QStringLiteral("#1e212b");
#else
const QString own = QStringLiteral("busnes"), ownName = QStringLiteral("Busnes"), other = QStringLiteral("heather");
const QString ownLightBg = QStringLiteral("#f8f6f0"), ownDarkBg = QStringLiteral("#182326");
#endif
const QString ownPair = own + QStringLiteral("-pair");

const double minContrast = 4.5, minAccentDanger = 20, minOther = 10;

} // namespace

class TestTheme : public QObject {
    Q_OBJECT

private slots:
    void sixPairsOfTwelveHalves()
    {
        QCOMPARE(pairs().size(), 6);
        QCOMPARE(halves().size(), 12);
        QStringList names;
        for (const Pair &p : pairs()) {
            names << p.name;
            QCOMPARE(half(p.id, false).id, p.light);
            QCOMPARE(half(p.id, true).id, p.dark);
            QVERIFY(!half(p.id, false).dark);
            QVERIFY(half(p.id, true).dark);
        }
        QCOMPARE(names, (QStringList{ownName, QStringLiteral("Matter"), QStringLiteral("Keystone"),
                                     QStringLiteral("Forest"), QStringLiteral("Damson"), QStringLiteral("Nord")}));
        QCOMPARE(pairs().first().id, QStringLiteral(KY_DEFAULT_PAIR));
    }

    // Spot values copied from ky-ui 0.22.0 tokens.css and themes.js.
    void valuesMatchKyUi()
    {
        const Half &light = half(ownPair, false), &dark = half(ownPair, true);
        QCOMPARE(light.bg.name(), ownLightBg);
        QCOMPARE(dark.bg.name(), ownDarkBg);
#if KY_BRAND_KROTRI
        QCOMPARE(light.accent.name(), QStringLiteral("#5b4482"));
        QCOMPARE(light.pressed.name(), QStringLiteral("#efeff0")); // color-mix(#ffffff 93%, #1b1e2b)
        QCOMPARE(dark.accent.name(), QStringLiteral("#baa6e3"));
#else
        QCOMPARE(light.accent.name(), QStringLiteral("#bf3f18"));
        QCOMPARE(dark.accent.name(), QStringLiteral("#f5865f"));
#endif
        QCOMPARE(light.danger.name(), QStringLiteral("#a8174e"));
        QCOMPARE(light.warning.name(), QStringLiteral("#7a5f00"));
        QCOMPARE(light.success.name(), QStringLiteral("#267442"));
        QCOMPARE(dark.danger.name(), QStringLiteral("#ff8fb1"));
        QCOMPARE(half(QStringLiteral("keystone-pair"), false).accent.name(), QStringLiteral("#4c42b3"));
        QCOMPARE(half(QStringLiteral("keystone-pair"), true).bg.name(), QStringLiteral("#13141f"));
        QCOMPARE(half(QStringLiteral("damson-pair"), false).danger.name(), QStringLiteral("#bd2315"));
        QCOMPARE(half(QStringLiteral("damson-pair"), true).danger.name(), QStringLiteral("#ff9173"));
        QCOMPARE(half(QStringLiteral("forest-pair"), false).success.name(), QStringLiteral("#00737a"));
        QCOMPARE(half(QStringLiteral("forest-pair"), true).success.name(), QStringLiteral("#6ee0d0"));
        QCOMPARE(half(QStringLiteral("nord-pair"), true).danger.name(), QStringLiteral("#ecc4c8"));
        QCOMPARE(half(QStringLiteral("nord-pair"), true).success.name(), QStringLiteral("#bcd4aa"));
        QCOMPARE(soft(light.danger, light.panel).name(), mix(light.danger, 12, light.panel).name());
    }

    // ky-ui's status gate for every half: text contrast on bg, panel and its own tint, and
    // CIEDE2000 distance between accent and each status, and between the statuses.
    void statusColoursPassTheKyUiGate()
    {
        int checks = 0;
        QStringList failures;
        const auto expect = [&](const Half &h, const QString &what, double value, double min) {
            ++checks;
            if (!(value >= min))
                failures << QStringLiteral("%1: %2 %3 < %4").arg(h.id, what).arg(value, 0, 'f', 2).arg(min);
        };
        for (const Half &h : halves()) {
            const QList<QPair<QString, QColor>> status{{QStringLiteral("danger"), h.danger},
                                                       {QStringLiteral("warning"), h.warning},
                                                       {QStringLiteral("success"), h.success}};
            for (const auto &[name, colour] : status) {
                expect(h, name + QStringLiteral(" on bg"), contrast(colour, h.bg), minContrast);
                expect(h, name + QStringLiteral(" on panel"), contrast(colour, h.panel), minContrast);
                expect(h, name + QStringLiteral(" on its tint"), contrast(colour, soft(colour, h.panel)), minContrast);
            }
            expect(h, QStringLiteral("ΔE accent-danger"), deltaE(h.accent, h.danger), minAccentDanger);
            expect(h, QStringLiteral("ΔE accent-warning"), deltaE(h.accent, h.warning), minOther);
            expect(h, QStringLiteral("ΔE accent-success"), deltaE(h.accent, h.success), minOther);
            expect(h, QStringLiteral("ΔE danger-warning"), deltaE(h.danger, h.warning), minOther);
            expect(h, QStringLiteral("ΔE danger-success"), deltaE(h.danger, h.success), minOther);
            expect(h, QStringLiteral("ΔE warning-success"), deltaE(h.warning, h.success), minOther);
        }
        QVERIFY2(failures.isEmpty(), qPrintable(failures.join(QLatin1Char('\n'))));
        QCOMPARE(checks, 180); // as ky-ui: 15 per half
    }

    // What the app draws besides statuses: text, filled buttons and the plain notice.
    void appTextIsReadable()
    {
        for (const Half &h : halves()) {
            QVERIFY2(contrast(h.ink, h.bg) >= minContrast && contrast(h.ink, h.panel) >= minContrast, qPrintable(h.id));
            QVERIFY2(contrast(h.muted, h.bg) >= minContrast && contrast(h.muted, h.panel) >= minContrast, qPrintable(h.id));
            QVERIFY2(contrast(h.accent, h.bg) >= minContrast, qPrintable(h.id)); // legal links
            QVERIFY2(contrast(h.accentInk, h.accent) >= minContrast, qPrintable(h.id));
            QVERIFY2(contrast(h.bg, h.danger) >= minContrast, qPrintable(h.id)); // destructive confirm button
            QVERIFY2(contrast(h.bg, h.ink) >= minContrast, qPrintable(h.id));    // plain notice
            for (const QColor &status : {h.danger, h.warning, h.success})
                QVERIFY2(contrast(h.ink, soft(status, h.panel)) >= minContrast, qPrintable(h.id)); // status notice
        }
    }

    // The ported math gives ky-ui's own results.
    void portedMathMatchesKyUi()
    {
        QCOMPARE(qRound(contrast(QColor(0xa8, 0x17, 0x4e), QColor(0xff, 0xff, 0xff)) * 1000), 7248);
        QCOMPARE(mix(QColor(0xa8, 0x17, 0x4e), 12, QColor(0xff, 0xff, 0xff)).name(), QStringLiteral("#f5e3ea"));
        // Sharma, Wu and Dalal, test pair 1.
        QCOMPARE(qRound(ciede2000({50, 2.6772, -79.7751}, {50, 0, -82.7485}) * 10000), 20425);
        QVERIFY(std::abs(deltaE(QColor(0, 0, 0), QColor(255, 255, 255)) - 100) < 0.01);
    }

    void migration_data()
    {
        QTest::addColumn<QString>("saved");
        QTest::addColumn<QString>("mode");
        QTest::addColumn<QString>("pair");
        QTest::addColumn<QString>("expectedMode");
        const QString system = QStringLiteral("system"), light = QStringLiteral("light"), dark = QStringLiteral("dark");
        QTest::newRow("nothing saved") << QString() << QString() << ownPair << system;
        QTest::newRow("own light id") << own + QStringLiteral("-light") << QString() << ownPair << light;
        QTest::newRow("own dark id") << own + QStringLiteral("-dark") << system << ownPair << dark;
        QTest::newRow("own light name") << ownName + QStringLiteral(" Light") << QString() << ownPair << light;
        QTest::newRow("own dark name") << ownName + QStringLiteral(" Dark") << QString() << ownPair << dark;
        QTest::newRow("other build's pair keeps mode") << other + QStringLiteral("-pair") << dark << ownPair << dark;
        QTest::newRow("other build's light id") << other + QStringLiteral("-light") << dark << ownPair << light;
        QTest::newRow("other build's dark id") << other + QStringLiteral("-dark") << QString() << ownPair << dark;
        QTest::newRow("other build's light name") << (other.left(1).toUpper() + other.mid(1) + QStringLiteral(" Light")) << QString() << ownPair << light;
        QTest::newRow("other build's dark name") << (other.left(1).toUpper() + other.mid(1) + QStringLiteral(" Dark")) << QString() << ownPair << dark;
        QTest::newRow("system") << system << QString() << ownPair << system;
        QTest::newRow("retired: Ocean pair") << QStringLiteral("ocean-pair") << dark << ownPair << system;
        QTest::newRow("retired: Ky pair") << QStringLiteral("ky-pair") << light << ownPair << system;
        QTest::newRow("retired: Ocean half") << QStringLiteral("white-cliffs") << QString() << ownPair << system;
        QTest::newRow("retired: Ky half") << QStringLiteral("patina-ky") << QString() << ownPair << system;
        QTest::newRow("removed: coffee") << QStringLiteral("coffee") << dark << ownPair << system;
        QTest::newRow("removed: cyber-punk") << QStringLiteral("cyber-punk") << QString() << ownPair << system;
        QTest::newRow("removed: oled") << QStringLiteral("oled") << light << ownPair << system;
        QTest::newRow("removed: tropic-night") << QStringLiteral("tropic-night") << QString() << ownPair << system;
        QTest::newRow("garbage") << QStringLiteral("<script>") << dark << ownPair << system;
        QTest::newRow("pair keeps mode") << QStringLiteral("nord-pair") << dark << QStringLiteral("nord-pair") << dark;
        QTest::newRow("pair, bad mode") << QStringLiteral("damson-pair") << QStringLiteral("sepia") << QStringLiteral("damson-pair") << system;
        QTest::newRow("current half id") << QStringLiteral("keystone-dark") << QString() << QStringLiteral("keystone-pair") << dark;
        QTest::newRow("current half alias") << QStringLiteral("Paper Clean") << QString() << QStringLiteral("nord-pair") << light;
    }

    void migration()
    {
        QFETCH(QString, saved);
        QFETCH(QString, mode);
        QFETCH(QString, pair);
        QFETCH(QString, expectedMode);
        const Choice c = migrate(saved, mode);
        QCOMPARE(c.pair, pair);
        QCOMPARE(c.mode, expectedMode);
    }

    // A stored removed or half choice is rewritten once; a fresh install writes nothing.
    void storedChoiceIsMigratedOnLoad()
    {
        QTemporaryDir dir;
        const QString file = dir.filePath(QStringLiteral("config/theme.ini"));
        {
            Theme fresh(file);
            QCOMPARE(fresh.pair(), ownPair);
            QCOMPARE(fresh.mode(), QStringLiteral("system"));
            QVERIFY(!QFile::exists(file));
        }
        {
            QSettings old(file, QSettings::IniFormat);
            old.setValue(QStringLiteral("pair"), own + QStringLiteral("-dark"));
            old.setValue(QStringLiteral("mode"), QStringLiteral("system"));
        }
        {
            Theme t(file);
            QCOMPARE(t.pair(), ownPair);
            QCOMPARE(t.mode(), QStringLiteral("dark"));
            QVERIFY(t.dark());
            QCOMPARE(t.halfName(), ownName + QStringLiteral(" Dark"));
            QCOMPARE(QSettings(file, QSettings::IniFormat).value(QStringLiteral("pair")).toString(), ownPair);
        }
        QSettings(file, QSettings::IniFormat).setValue(QStringLiteral("pair"), QStringLiteral("space"));
        Theme removed(file);
        QCOMPARE(removed.pair(), ownPair);
        QCOMPARE(removed.mode(), QStringLiteral("system"));
        QCOMPARE(QSettings(file, QSettings::IniFormat).value(QStringLiteral("mode")).toString(), QStringLiteral("system"));
    }

    // Only the two lines of the choice change, and nothing else beside or in the file does.
    void theFileKeepsWhatIsNotOurs()
    {
        QTemporaryDir dir;
        const QString file = dir.filePath(QStringLiteral("theme.ini")), lock = file + QStringLiteral(".lock");
        const auto put = [](const QString &path, const QByteArray &text) {
            QFile f(path);
            return f.open(QIODevice::WriteOnly) && f.write(text) == text.size() && f.setFileTime(QDateTime::currentDateTime().addDays(-1), QFileDevice::FileModificationTime);
        };
        const auto bytes = [](const QString &path) {
            QFile f(path);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("none");
        };
        const QByteArray pair = ownPair.toUtf8();
        QVERIFY(put(lock, "somebody's"));
        for (const auto &t : {std::make_pair(QByteArray(), QByteArray("[General]\npair=@\nmode=dark\n")),
                              std::make_pair(QByteArray("[General]\nlater=1\nmode=light\npair=nord-pair\n\n[More]\nmode=7\n"),
                                             QByteArray("[General]\npair=@\nmode=dark\nlater=1\n\n[More]\nmode=7\n"))}) {
            QVERIFY(put(file, t.first));
            Theme theme(file);
            theme.setPair(ownPair);
            theme.setMode(QStringLiteral("dark"));
            QCOMPARE(bytes(file), QByteArray(t.second).replace("@", pair));
            QCOMPARE(QSettings(file, QSettings::IniFormat).status(), QSettings::NoError);
            QCOMPARE(Theme(file).mode(), QStringLiteral("dark"));
        }
        QCOMPARE(bytes(lock), QByteArray("somebody's"));
        QCOMPARE(QDir(dir.path()).entryList(QDir::Files), (QStringList{QStringLiteral("theme.ini"), QStringLiteral("theme.ini.lock")}));
    }

    void choiceFollowsSystemAndPersists()
    {
        QTemporaryDir dir;
        const QString file = dir.filePath(QStringLiteral("theme.ini"));
        Theme t(file);
        QSignalSpy changed(&t, &Theme::changed);
        QVERIFY(!t.dark());
        QCOMPARE(t.colors().value(QStringLiteral("bg")).value<QColor>().name(), ownLightBg);
        t.setSystemDark(true);
        QVERIFY(t.dark());
        QCOMPARE(t.colors().value(QStringLiteral("bg")).value<QColor>().name(), ownDarkBg);
        QCOMPARE(changed.count(), 1);

        t.setMode(QStringLiteral("light"));
        t.setSystemDark(false);
        t.setSystemDark(true); // a forced half ignores the system
        QVERIFY(!t.dark());
        QCOMPARE(changed.count(), 2);
        t.setMode(QStringLiteral("sepia"));
        t.setPair(QStringLiteral("coffee"));
        t.setPair(own + QStringLiteral("-dark")); // halves are not pairs
        QCOMPARE(changed.count(), 2);
        t.setPair(QStringLiteral("forest-pair"));
        QCOMPARE(t.halfName(), QStringLiteral("Forest Light"));
        QCOMPARE(t.colors().value(QStringLiteral("success")).value<QColor>().name(), QStringLiteral("#00737a"));

        Theme again(file);
        QCOMPARE(again.pair(), QStringLiteral("forest-pair"));
        QCOMPARE(again.mode(), QStringLiteral("light"));
    }
};

QTEST_GUILESS_MAIN(TestTheme)
#include "test_theme.moc"
