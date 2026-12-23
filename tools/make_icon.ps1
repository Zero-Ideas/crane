# Makes assets/crane.ico from assets/crane.png. Run it after changing the picture:
#   powershell -ExecutionPolicy Bypass -File tools/make_icon.ps1
Add-Type -AssemblyName System.Drawing
Add-Type -ReferencedAssemblies System.Drawing -TypeDefinition @'
using System; using System.Drawing; using System.Drawing.Drawing2D; using System.Drawing.Imaging; using System.IO; using System.Collections.Generic;
public static class CraneIcon {
    // Small sizes would lose the thin lines, so the dark ones are widened first.
    static Bitmap Widen(Bitmap b, int r) {
        int w = b.Width, h = b.Height; var o = new Bitmap(w, h); var dark = new bool[w, h];
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) dark[x, y] = b.GetPixel(x, y).GetBrightness() < 0.35f;
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
            bool near = false;
            for (int j = -r; j <= r && !near; j++) for (int i = -r; i <= r && !near; i++)
                near = i * i + j * j <= r * r && x + i >= 0 && x + i < w && y + j >= 0 && y + j < h && dark[x + i, y + j];
            o.SetPixel(x, y, near ? Color.FromArgb(24, 24, 28) : b.GetPixel(x, y));
        }
        return o;
    }
    public static void Make(string png, string ico) {
        int[] sizes = {16, 20, 24, 32, 40, 48, 64, 128, 256};
        var images = new List<byte[]>();
        using (var src = new Bitmap(png)) foreach (int s in sizes) {
            int widen = s <= 20 ? 7 : s <= 24 ? 5 : s <= 32 ? 3 : s <= 48 ? 1 : 0;
            using (var from = widen > 0 ? Widen(src, widen) : new Bitmap(src)) using (var to = new Bitmap(s, s, PixelFormat.Format32bppArgb)) {
                using (var g = Graphics.FromImage(to)) using (var wrap = new ImageAttributes()) {
                    wrap.SetWrapMode(WrapMode.TileFlipXY);   // no pale edge
                    g.InterpolationMode = InterpolationMode.HighQualityBicubic; g.PixelOffsetMode = PixelOffsetMode.HighQuality;
                    g.DrawImage(from, new Rectangle(0, 0, s, s), 0, 0, from.Width, from.Height, GraphicsUnit.Pixel, wrap);
                }
                var m = new MemoryStream();
                if (s == 256) to.Save(m, ImageFormat.Png);
                else {
                    var w = new BinaryWriter(m); int mask = (s + 31) / 32 * 4 * s;
                    w.Write(40); w.Write(s); w.Write(s * 2); w.Write((short)1); w.Write((short)32); w.Write(0); w.Write(s * s * 4 + mask); w.Write(0); w.Write(0); w.Write(0); w.Write(0);
                    for (int y = s - 1; y >= 0; y--) for (int x = 0; x < s; x++) w.Write(to.GetPixel(x, y).ToArgb());
                    w.Write(new byte[mask]);
                }
                images.Add(m.ToArray());
            }
        }
        using (var f = new BinaryWriter(File.Create(ico))) {
            f.Write((short)0); f.Write((short)1); f.Write((short)sizes.Length);
            int at = 6 + 16 * sizes.Length;
            for (int i = 0; i < sizes.Length; i++) {
                f.Write((byte)sizes[i]); f.Write((byte)sizes[i]); f.Write((short)0); f.Write((short)1); f.Write((short)32); f.Write(images[i].Length); f.Write(at); at += images[i].Length;   // 256 is written as 0
            }
            foreach (var b in images) f.Write(b);
        }
    }
}
'@
$assets = Join-Path (Split-Path $PSScriptRoot) 'assets'
[CraneIcon]::Make((Join-Path $assets 'crane.png'), (Join-Path $assets 'crane.ico'))
