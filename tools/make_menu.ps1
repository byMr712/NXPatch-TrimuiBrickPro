param(
    [string]$Ver = '1.2',
    [ValidateSet('ru', 'en')]
    [string]$Lang = 'ru',
    [string]$FontPath = (Join-Path $PSScriptRoot 'font1.ttf'),
    [string]$OutDir = (Join-Path $PSScriptRoot '..\port\Tools\.nxredux')
)

# Генератор картинок патчера: menu0..3.bmp (подсказки A/B) и menu0b..3b.bmp (B/A),
# плюс экраны обновления: badver*, updcheck, updoffer*, updnone, updstage*, upderr*.
# Рисует ровно то, что показывает mr712menu: заголовок, пункты, описание и подсказки.
# Язык задаётся -Lang ru|en; шрифт не входит в репозиторий: положите рядом
# font1.ttf или передайте -FontPath. Размер картинок 1024x768, 24 бита.

Add-Type -AssemblyName System.Drawing

if (-not (Test-Path -LiteralPath $FontPath)) {
    throw "Не найден шрифт: $FontPath (передайте -FontPath путь к ttf)"
}
if (-not (Test-Path -LiteralPath $OutDir)) {
    throw "Не найдена папка вывода: $OutDir"
}

$W = 1024; $H = 768
$pfc = New-Object System.Drawing.Text.PrivateFontCollection
$pfc.AddFontFile($FontPath)
$fam = $pfc.Families[0]
$px = [System.Drawing.GraphicsUnit]::Pixel

$fTitle  = New-Object System.Drawing.Font($fam, 32, [System.Drawing.FontStyle]::Bold, $px)
$fItem   = New-Object System.Drawing.Font($fam, 44, [System.Drawing.FontStyle]::Regular, $px)
$fSel    = New-Object System.Drawing.Font($fam, 44, [System.Drawing.FontStyle]::Bold, $px)
$fDesc   = New-Object System.Drawing.Font($fam, 32, [System.Drawing.FontStyle]::Regular, $px)
$fDlgTtl = New-Object System.Drawing.Font($fam, 42, [System.Drawing.FontStyle]::Bold, $px)
$fDlgMsg = New-Object System.Drawing.Font($fam, 38, [System.Drawing.FontStyle]::Regular, $px)
$fBtn    = New-Object System.Drawing.Font($fam, 40, [System.Drawing.FontStyle]::Regular, $px)
$fBtnSel = New-Object System.Drawing.Font($fam, 40, [System.Drawing.FontStyle]::Bold, $px)
$fFoot   = New-Object System.Drawing.Font($fam, 29, [System.Drawing.FontStyle]::Regular, $px)
$fBar    = New-Object System.Drawing.Font($fam, 34, [System.Drawing.FontStyle]::Regular, $px)

$white = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(235, 238, 240))
$grey  = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(150, 155, 160))
$dim   = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(120, 125, 130))
$rowBg = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(22, 22, 25))
$bar   = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(230, 234, 236))
$rule  = New-Object System.Drawing.Pen([System.Drawing.Color]::FromArgb(34, 255, 255, 255), 1)

if ($Lang -eq 'en') {
    $T = @{
        verLabel = "Patch version $Ver"
        items = @(
            @('Install patch',       'Applies all patch features: console search, Continue row, in-game menu and more'),
            @('Remove patch',        'Restores your firmware to the stock NX Redux version'),
            @('Check for updates',   'Checks the latest patch release on GitHub and offers to update'),
            @('Exit',                'Return to the menu without changing anything')
        )
        selWord = 'SELECT'; backWord = 'BACK'; cancelWord = 'CANCEL'
        dlgFooter = 'A — SELECT      B — CANCEL'
        badverTitle = 'Patch does not match this firmware'
        badverMsg = 'This patch version is for NX Redux 2.5.1, but the console runs a different firmware. Check for patch updates — a newer version may already support your firmware.'
        checkTitle = 'Checking for updates'
        checkBtn = 'Check for updates'
        checkMsg = 'Looking up the latest release on GitHub. This may take a few seconds.'
        offerTitle = 'Update available'
        offerMsg = 'A new patch release is available on GitHub. Download and install it — the patch is applied right away.'
        dlBtn = 'Download and install'
        cancelBtn = 'Cancel'
        noneTitle = 'No new versions'
        noneMsg = 'You already have the latest patch version. When a new one is released, it will appear here.'
        stageTitle = 'Patch update'
        stageMsg1 = 'Downloading the archive…'
        stageMsg2 = 'Verifying integrity…'
        stageMsg3 = 'Extracting the archive…'
        stageMsg4 = 'Installing files…'
        stageMsg5 = 'Done'
        stageWord = 'Step'; stageOf = 'of'
        noPower = 'Do not turn off the console.'
        wait = 'PLEASE WAIT…'
        errTitle = 'Update failed'
        errMsg = 'Check your internet connection and try again. The patch on the card was not changed.'
        retryBtn = 'Retry'
        msgInstall = 'Installing patch…'
        msgRemove = 'Removing patch…'
        msgExit = 'Exiting…'
    }
} else {
    $T = @{
        verLabel = "Версия патча $Ver"
        items = @(
            @('Установка патча',      'Добавит русский язык, изменит логотип загрузки, меню инструментов и другие изменения'),
            @('Удаление патча',       'Вернёт вашу прошивку к обычной версии NX Redux'),
            @('Проверить обновления', 'Проверит последний релиз патча на GitHub и предложит обновиться'),
            @('Выйти',                'Вернуться в меню, ничего не меняя')
        )
        selWord = 'ВЫБРАТЬ'; backWord = 'НАЗАД'; cancelWord = 'ОТМЕНА'
        dlgFooter = 'A — ВЫБРАТЬ      B — ОТМЕНА'
        badverTitle = 'Патч не подходит для этой прошивки'
        badverMsg = 'Эта версия патча рассчитана на NX Redux 2.5.1, а на консоли установлена другая прошивка. Проверьте обновления патча — возможно, новая версия уже поддерживает вашу прошивку.'
        checkTitle = 'Проверка обновлений'
        checkBtn = 'Проверить обновления'
        checkMsg = 'Смотрю последний релиз на GitHub. Это может занять несколько секунд.'
        offerTitle = 'Доступно обновление'
        offerMsg = 'На GitHub вышел новый релиз патча. Скачайте и установите его — патч применится сразу.'
        dlBtn = 'Скачать и установить'
        cancelBtn = 'Отмена'
        noneTitle = 'Новых версий нет'
        noneMsg = 'У вас уже последняя версия патча. Когда выйдет новая, она появится здесь.'
        stageTitle = 'Обновление патча'
        stageMsg1 = 'Скачивание архива…'
        stageMsg2 = 'Проверка целостности…'
        stageMsg3 = 'Распаковка архива…'
        stageMsg4 = 'Установка файлов…'
        stageMsg5 = 'Готово'
        stageWord = 'Этап'; stageOf = 'из'
        noPower = 'Не выключайте консоль.'
        wait = 'ПОДОЖДИТЕ…'
        errTitle = 'Не удалось обновиться'
        errMsg = 'Проверьте подключение к интернету и попробуйте ещё раз. Патч на карте не изменён.'
        retryBtn = 'Повторить'
        msgInstall = 'Установка патча…'
        msgRemove = 'Удаление патча…'
        msgExit = 'Выход…'
    }
}

$items = $T.items
$verLabel = $T.verLabel

function Wrap($text, $font, $maxW) {
    $words = $text -split ' '
    $lines = @(); $cur = ''
    foreach ($w in $words) {
        $try = if ($cur) { "$cur $w" } else { $w }
        if ($g.MeasureString($try, $font).Width -le $maxW) { $cur = $try }
        else { if ($cur) { $lines += $cur }; $cur = $w }
    }
    if ($cur) { $lines += $cur }
    return $lines
}

function New-Frame {
    $bmp = New-Object System.Drawing.Bitmap($W, $H, [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
    $script:g = [System.Drawing.Graphics]::FromImage($bmp)
    $script:g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $script:g.TextRenderingHint = [System.Drawing.Text.TextRenderingHint]::AntiAlias
    $script:g.Clear([System.Drawing.Color]::FromArgb(10, 10, 12))
    return $bmp
}

function Save-Frame($bmp, $name) {
    $script:g.Dispose()
    $out = Join-Path $OutDir $name
    $bmp.Save($out, [System.Drawing.Imaging.ImageFormat]::Bmp)
    $bmp.Dispose()
    Write-Output $out
}

function Draw-Footer([string]$hints) {
    $script:g.DrawString($hints, $fFoot, $dim, 60, 706)
    $vw = $script:g.MeasureString($verLabel, $fFoot).Width
    $script:g.DrawString($verLabel, $fFoot, $dim, ($W - 60 - $vw), 706)
}

# --- главное меню: 4 пункта, две раскладки кнопок (A/B и B/A) ---
# $suffix = '' (A/B) или 'b' (B/A)
foreach ($set in @(@('', 'A', 'B'), @('b', 'B', 'A'))) {
    $suffix = $set[0]; $conf = $set[1]; $back = $set[2]
    for ($s = 0; $s -lt $items.Count; $s++) {
        $bmp = New-Frame
        $g.DrawString('NX REDUX  ·  Mr712 Patch', $fTitle, $white, 60, 48)

        $y = 150
        for ($i = 0; $i -lt $items.Count; $i++) {
            $sel = ($i -eq $s)
            if ($sel) {
                $g.FillRectangle($rowBg, 44, ($y - 12), ($W - 88), 64)
                $g.FillRectangle($bar, 44, ($y - 12), 3, 64)
            }
            $font = if ($sel) { $fSel } else { $fItem }
            $brush = if ($sel) { $white } else { $grey }
            $g.DrawString($items[$i][0], $font, $brush, 70, $y)
            $y += 80
        }

        $g.DrawLine($rule, 60, 470, ($W - 60), 470)
        $yy = 500
        foreach ($line in (Wrap $items[$s][1] $fDesc 880)) {
            $g.DrawString($line, $fDesc, $white, 60, $yy)
            $yy += 42
        }

        Draw-Footer "$conf — $($T.selWord)      $back — $($T.backWord)"
        Save-Frame $bmp "menu${s}${suffix}.bmp"
    }
}

# --- экраны обновления ---
# name, title, message, buttons, footer; для 2 кнопок рисуется по файлу на выбор.
$dialogs = @(
    @{ name='badver';   title=$T.badverTitle; msg=$T.badverMsg;
       buttons=@($T.checkBtn, $T.cancelBtn); footer=$T.dlgFooter },
    @{ name='updcheck'; title=$T.checkTitle; msg=$T.checkMsg;
       buttons=@(); footer=$T.wait },
    @{ name='updoffer'; title=$T.offerTitle; msg=$T.offerMsg;
       buttons=@($T.dlBtn, $T.cancelBtn); footer=$T.dlgFooter },
    @{ name='updnone';  title=$T.noneTitle; msg=$T.noneMsg;
       buttons=@($T.cancelBtn); footer=$T.dlgFooter },
    @{ name='updstage1'; title=$T.stageTitle;
       msg=$T.stageMsg1; bar='[=>          ]'; stage=1;
       buttons=@(); footer=$T.wait },
    @{ name='updstage2'; title=$T.stageTitle;
       msg=$T.stageMsg2; bar='[===>        ]'; stage=2;
       buttons=@(); footer=$T.wait },
    @{ name='updstage3'; title=$T.stageTitle;
       msg=$T.stageMsg3; bar='[======>     ]'; stage=3;
       buttons=@(); footer=$T.wait },
    @{ name='updstage4'; title=$T.stageTitle;
       msg=$T.stageMsg4; bar='[=========>  ]'; stage=4;
       buttons=@(); footer=$T.wait },
    @{ name='updstage5'; title=$T.stageTitle;
       msg=$T.stageMsg5; bar='[============]'; stage=5;
       buttons=@(); footer=$T.wait },
    @{ name='upderr';   title=$T.errTitle; msg=$T.errMsg;
       buttons=@($T.retryBtn, $T.cancelBtn); footer=$T.dlgFooter }
)

foreach ($d in $dialogs) {
    $buttons = @($d.buttons)
    $count = $buttons.Count
    $variants = if ($count -eq 0) { @(0) } else { 0..($count - 1) }
    foreach ($s in $variants) {
        $bmp = New-Frame
        $g.DrawString($d.title, $fDlgTtl, $white, 60, 48)
        $g.DrawLine($rule, 60, 142, ($W - 60), 142)

        $yy = 180
        foreach ($line in (Wrap $d.msg $fDlgMsg 900)) {
            $g.DrawString($line, $fDlgMsg, $white, 60, $yy)
            $yy += 54
        }

        if ($d.bar) {
            $g.DrawString($d.bar, $fBar, $white, 60, 295)
            $g.DrawString("$($T.stageWord) $($d.stage) $($T.stageOf) 5", $fDesc, $grey, 60, 395)
            $g.DrawString($T.noPower, $fFoot, $dim, 60, 455)
        }

        $y = 520
        for ($i = 0; $i -lt $count; $i++) {
            $sel = ($i -eq $s)
            if ($sel) {
                $g.FillRectangle($rowBg, 44, ($y - 14), ($W - 88), 72)
                $g.FillRectangle($bar, 44, ($y - 14), 3, 72)
            }
            $font = if ($sel) { $fBtnSel } else { $fBtn }
            $brush = if ($sel) { $white } else { $grey }
            $g.DrawString($buttons[$i], $font, $brush, 70, $y)
            $y += 84
        }

        Draw-Footer $d.footer
        $name = if ($count -eq 0) { "$($d.name).bmp" } else { "$($d.name)${s}.bmp" }
        Save-Frame $bmp $name
    }
}

# --- экраны-заставки на время установки/удаления/выхода ---
# mr712menu требует msg0..2.bmp: без них меню не запускается.
$msgScreens = @(
    @{ name='msg0'; text=$T.msgInstall },
    @{ name='msg1'; text=$T.msgRemove },
    @{ name='msg2'; text=$T.msgExit }
)
$sfMsg = New-Object System.Drawing.StringFormat
$sfMsg.Alignment = [System.Drawing.StringAlignment]::Center
$sfMsg.LineAlignment = [System.Drawing.StringAlignment]::Center
foreach ($m in $msgScreens) {
    $bmp = New-Frame
    $rect = [System.Drawing.RectangleF]::new(0, 0, $W, $H)
    $g.DrawString($m.text, $fDlgMsg, $white, $rect, $sfMsg)
    Save-Frame $bmp "$($m.name).bmp"
}
$sfMsg.Dispose()
