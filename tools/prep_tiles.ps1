# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

<#
.SYNOPSIS
    把设计好的整张磁贴图（例如 1254x1254 的 AI 出图）整理成能进镜像库的 3x 素材。

.DESCRIPTION
    磁贴在屏幕上是 132x132，源图从 1000px 以上直接降到 132 会有两个问题：
      1) 单步 bicubic 一次缩 9.5 倍，边缘出现锯齿和摩尔纹；
      2) AI 出图四周带 8%~15% 的透明留白和零散杂色噪点，原样贴上磁贴只有
         110px 大，看着比邻居小一圈。
    所以这里先裁到"不透明内容包围盒"，再按 2 的幂次分级缩小，最后做两件事：
      - aplha 低通清理：alpha < 阈值 的像素直接清零，干掉留白里的彩色噪点；
      - 底部压暗：磁贴底部要压一行名字，白字压在亮边上会糊，这里预先加一层
        从下往上的柔和黑（scrim），固件就不用额外画蒙版。

    产出是 <OutDir>/icon-<id>@132.png，@132 是"目标尺寸"（固件 1:1 贴 132px），
    pack_storage.ps1 会再把它缩到 132 并转成 LVGL 二进制。

.PARAMETER SourceDir
    原始大图目录，默认 assets\_source（该目录已进 .gitignore，不提交）。

.PARAMETER OutDir
    产出目录，默认 assets。文件名里的 id 取自源文件名 icon-<id>[...].png。

.PARAMETER Size
    产出边长，默认 396（132 的 3 倍）。改大没有收益：屏幕只显示 132。

.PARAMETER AlphaFloor
    alpha 低于该值的像素视为噪点清零，默认 20。

.PARAMETER ScrimStart
    压暗起点（占高度比例，从顶部算），默认 0.74。

.PARAMETER ScrimMax
    压暗最大强度（0~1），默认 0 = 不压。
    磁贴底部不再画 app 名字，压暗只会让图变脏；哪天真要在图上压字（例如回退磁贴）
    再给 0.4~0.6。

.EXAMPLE
    .\prep_tiles.ps1
    读 assets\_source 下所有 icon-*.png，产出 assets\icon-*@132.png。
#>
param(
    [string]$SourceDir = "",
    [string]$OutDir = "",
    [int]$Size = 396,
    [int]$AlphaFloor = 20,
    [int]$BodyAlpha = 200,
    [double]$PadRatio = 0.02,
    [double]$ScrimStart = 0.74,
    [double]$ScrimMax = 0.0
)

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing

$root = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($SourceDir)) {
    $SourceDir = Join-Path $root "assets\_source"
}
if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $root "assets"
}
if (-not (Test-Path $SourceDir)) {
    throw "找不到源图目录 $SourceDir"
}

# ---- 像素处理走 C#：PowerShell 逐像素循环太慢（39 万像素 x 5 张要几十秒）----
if (-not ("TilePrep" -as [type])) {
    Add-Type -TypeDefinition @"
using System;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;

public static class TilePrep
{
    /// <summary>不透明像素包围盒（已向外取整并裁到画布内）</summary>
    public static Rectangle AlphaBounds(Bitmap bmp, int threshold)
    {
        Rectangle r = new Rectangle(0, 0, bmp.Width, bmp.Height);
        BitmapData d = bmp.LockBits(r, ImageLockMode.ReadOnly, PixelFormat.Format32bppArgb);
        int minX = bmp.Width, minY = bmp.Height, maxX = -1, maxY = -1;
        byte[] buf = ReadPixels(d);
        int stride = Math.Abs(d.Stride);
        bmp.UnlockBits(d);

        for (int y = 0; y < bmp.Height; y++)
        {
            int rowOff = y * stride;
            for (int x = 0; x < bmp.Width; x++)
            {
                if (buf[rowOff + x * 4 + 3] > threshold)
                {
                    if (x < minX) minX = x;
                    if (x > maxX) maxX = x;
                    if (y < minY) minY = y;
                    if (y > maxY) maxY = y;
                }
            }
        }

        if (maxX < 0) return r;                       // 全透明：原样返回，交给上层报错
        return Rectangle.FromLTRB(minX, minY, maxX + 1, maxY + 1);
    }

    /// <summary>
    /// 分级缩到 target×target。
    /// 前面按 2 的幂次等比减半（保住细节），最后一步**各向异性**拉到正方：
    /// 磁贴主体在 AI 出图里常常是 1054x1039 / 1076x1029 这种略扁的圆角方，
    /// 等比缩完贴到屏幕上也跟着扁（4.6% 肉眼能看出来），所以这里补偿掉。
    /// </summary>
    public static Bitmap Shrink(Bitmap src, int target)
    {
        Bitmap cur = src;
        bool owned = false;
        while (cur.Width / 2 >= target && cur.Height / 2 >= target)
        {
            Bitmap step = Resize(cur, Math.Max(1, cur.Width / 2), Math.Max(1, cur.Height / 2));
            if (owned) cur.Dispose();
            cur = step;
            owned = true;
        }
        Bitmap fin = Resize(cur, target, target);
        if (owned) cur.Dispose();
        return fin;
    }

    /// <summary>按给定矩形裁剪（矩形已由调用方夹到画布内）</summary>
    public static Bitmap CropBox(Bitmap src, Rectangle box)
    {
        int x = Math.Max(0, Math.Min(box.X, src.Width - 1));
        int y = Math.Max(0, Math.Min(box.Y, src.Height - 1));
        int w = Math.Min(box.Width, src.Width - x);
        int h = Math.Min(box.Height, src.Height - y);

        Bitmap dst = new Bitmap(w, h, PixelFormat.Format32bppArgb);
        using (Graphics g = Graphics.FromImage(dst))
        {
            g.CompositingMode = CompositingMode.SourceCopy;
            g.InterpolationMode = InterpolationMode.NearestNeighbor;
            g.PixelOffsetMode = PixelOffsetMode.Half;
            g.DrawImage(src, new Rectangle(0, 0, w, h), new Rectangle(x, y, w, h), GraphicsUnit.Pixel);
        }
        return dst;
    }

    /// <summary>alpha 清零噪点 + 底部 scrim（两者都只改有像素的地方）</summary>
    public static void CleanupAndScrim(Bitmap bmp, int alphaFloor, double scrimStart, double scrimMax)
    {
        Rectangle r = new Rectangle(0, 0, bmp.Width, bmp.Height);
        BitmapData d = bmp.LockBits(r, ImageLockMode.ReadWrite, PixelFormat.Format32bppArgb);
        int startY = (int)(bmp.Height * scrimStart);
        int spanY = Math.Max(1, bmp.Height - startY);
        int stride = Math.Abs(d.Stride);
        byte[] buf = ReadPixels(d);

        for (int y = 0; y < bmp.Height; y++)
        {
            int rowOff = y * stride;
            double k = 1.0;
            if (y >= startY && scrimMax > 0)
            {
                double t = (double)(y - startY) / spanY;
                t = t * t * (3.0 - 2.0 * t);            // smoothstep
                k = 1.0 - scrimMax * t;
            }
            for (int x = 0; x < bmp.Width; x++)
            {
                int i = rowOff + x * 4;
                if (buf[i + 3] <= alphaFloor)
                {
                    buf[i + 0] = 0; buf[i + 1] = 0; buf[i + 2] = 0; buf[i + 3] = 0;
                    continue;
                }
                buf[i + 0] = (byte)(buf[i + 0] * k);
                buf[i + 1] = (byte)(buf[i + 1] * k);
                buf[i + 2] = (byte)(buf[i + 2] * k);
            }
        }

        WritePixels(d, buf);
        bmp.UnlockBits(d);
    }

    static byte[] ReadPixels(BitmapData d)
    {
        byte[] buf = new byte[Math.Abs(d.Stride) * d.Height];
        Marshal.Copy(d.Scan0, buf, 0, buf.Length);
        return buf;
    }

    static void WritePixels(BitmapData d, byte[] buf)
    {
        Marshal.Copy(buf, 0, d.Scan0, buf.Length);
    }

    static Bitmap Resize(Bitmap src, int w, int h)
    {
        Bitmap dst = new Bitmap(w, h, PixelFormat.Format32bppArgb);
        using (Graphics g = Graphics.FromImage(dst))
        {
            g.CompositingMode = CompositingMode.SourceCopy;
            g.InterpolationMode = InterpolationMode.HighQualityBicubic;
            g.PixelOffsetMode = PixelOffsetMode.HighQuality;
            g.SmoothingMode = SmoothingMode.HighQuality;
            g.Clear(Color.Transparent);
            using (ImageAttributes ia = new ImageAttributes())
            {
                ia.SetWrapMode(WrapMode.TileFlipXY);   // 避免边缘取到透明像素产生黑边
                g.DrawImage(src, new Rectangle(0, 0, w, h), 0, 0, src.Width, src.Height, GraphicsUnit.Pixel, ia);
            }
        }
        return dst;
    }
}
"@ -ReferencedAssemblies System.Drawing
}

# ---- 逐张处理 ---------------------------------------------------------------
$files = Get-ChildItem -LiteralPath $SourceDir -Filter "icon-*.png" -File
if ($files.Count -eq 0) {
    throw "源图目录里没有 icon-*.png: $SourceDir"
}

foreach ($f in $files) {
    if ($f.BaseName -notmatch '^icon-(?<id>.+?)(@\d+)?$') {
        Write-Warning "文件名不合规，跳过: $($f.Name)"
        continue
    }
    $id = $Matches['id']
    if ($id.Length -eq 0) {
        Write-Warning "取不到 id，跳过: $($f.Name)"
        continue
    }

    $src = [System.Drawing.Bitmap]::FromFile($f.FullName)
    try {
        if ($src.PixelFormat -ne [System.Drawing.Imaging.PixelFormat]::Format32bppArgb) {
            $tmp = New-Object System.Drawing.Bitmap $src.Width, $src.Height, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
            $g = [System.Drawing.Graphics]::FromImage($tmp)
            $g.CompositingMode = [System.Drawing.Drawing2D.CompositingMode]::SourceCopy
            $g.DrawImage($src, 0, 0, $src.Width, $src.Height)
            $g.Dispose(); $src.Dispose()
            $src = $tmp
        }

        # 裁切基准取"实体"（高 alpha）而不是含光晕的包围盒：AI 出图的磁贴主体常常
        # 是 1054x1039、1076x1029 这种略扁的圆角方，若按含光晕的盒子居中裁成正方，
        # 主体依旧扁着贴上去，屏幕上就能看出"不是正方形"。
        $body = [TilePrep]::AlphaBounds($src, $BodyAlpha)
        $pad = [int]([Math]::Max($body.Width, $body.Height) * $PadRatio)
        $box = New-Object System.Drawing.Rectangle ($body.X - $pad), ($body.Y - $pad), `
            ($body.Width + $pad * 2), ($body.Height + $pad * 2)
        $box.Intersect((New-Object System.Drawing.Rectangle 0, 0, $src.Width, $src.Height))

        $crop = [TilePrep]::CropBox($src, $box)
        $out = [TilePrep]::Shrink($crop, $Size)
        [TilePrep]::CleanupAndScrim($out, $AlphaFloor, $ScrimStart, $ScrimMax)

        $dst = Join-Path $OutDir ("icon-{0}@132.png" -f $id)
        $out.Save($dst, [System.Drawing.Imaging.ImageFormat]::Png)

        $kb = [math]::Round((Get-Item -LiteralPath $dst).Length / 1KB, 1)
        $ratio = $body.Width / $body.Height
        Write-Host ("  {0,-24} {1}x{1}  主体 {2}x{3}（{4:N3}）补偿 {5:N1}%  → {6,7:N1} KB" -f `
            (Split-Path $dst -Leaf), $out.Width, $body.Width, $body.Height, $ratio,
            (($ratio - 1) * 100), $kb)

        $out.Dispose(); $crop.Dispose()
    }
    finally {
        $src.Dispose()
    }
}

Write-Host ("完成：{0} 张 → {1}" -f $files.Count, $OutDir) -ForegroundColor Cyan
