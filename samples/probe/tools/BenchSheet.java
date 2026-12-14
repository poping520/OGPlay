import java.awt.Color;
import java.awt.Font;
import java.awt.Graphics2D;
import java.awt.RenderingHints;
import java.awt.image.BufferedImage;
import java.io.File;
import javax.imageio.ImageIO;

// Use the same JDK as the APK build. Frame labels sit outside the original image.
final class BenchSheet {
    public static void main(String[] args) throws Exception {
        int width = 800, height = 450, gap = 16, label = 40;
        int count = (args.length - 1) / 2, rows = (count + 1) / 2;
        BufferedImage sheet =
            new BufferedImage(width * 2 + gap * 3, (height + label + gap) * rows + gap, BufferedImage.TYPE_INT_RGB);
        Graphics2D g = sheet.createGraphics();
        g.setColor(new Color(0x11141b));
        g.fillRect(0, 0, sheet.getWidth(), sheet.getHeight());
        g.setRenderingHint(RenderingHints.KEY_INTERPOLATION, RenderingHints.VALUE_INTERPOLATION_BICUBIC);
        g.setRenderingHint(RenderingHints.KEY_TEXT_ANTIALIASING, RenderingHints.VALUE_TEXT_ANTIALIAS_ON);
        for (int i = 0; i < count; i++) {
            File file = new File(args[2 * i + 2]);
            int x = gap + i % 2 * (width + gap), y = gap + i / 2 * (height + label + gap);
            g.setFont(new Font(Font.SANS_SERIF, Font.BOLD, 20));
            g.setColor(new Color(0x66e6e2));
            g.drawString("0" + (i + 1), x, y + 25);
            g.setColor(Color.WHITE);
            g.drawString(args[2 * i + 1], x + 44, y + 25);
            g.setFont(new Font(Font.MONOSPACED, Font.PLAIN, 17));
            g.setColor(new Color(0xb2bccf));
            String frame = "FRAME " + file.getName().replace(".png", "");
            g.drawString(frame, x + width - g.getFontMetrics().stringWidth(frame), y + 25);
            g.drawImage(ImageIO.read(file), x, y + label, width, height, null);
        }
        g.dispose();
        ImageIO.write(sheet, "png", new File(args[0]));
    }
}
