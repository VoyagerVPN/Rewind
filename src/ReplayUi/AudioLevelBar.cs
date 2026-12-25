using System.Windows;
using System.Windows.Media;

namespace Rewind.Preview;

public sealed class AudioLevelBar : FrameworkElement
{
    private static readonly double[] Ticks = [0.2, 0.4, 0.6, 0.8, 0.9];

    private static readonly DependencyProperty TrackBrushProperty = DependencyProperty.Register(nameof(TrackBrush), typeof(Brush), typeof(AudioLevelBar),
        new FrameworkPropertyMetadata(null, FrameworkPropertyMetadataOptions.AffectsRender, OnTrackBrushChanged));
    private static readonly DependencyProperty InkBrushProperty = DependencyProperty.Register(nameof(InkBrush), typeof(Brush), typeof(AudioLevelBar),
        new FrameworkPropertyMetadata(null, FrameworkPropertyMetadataOptions.AffectsRender, OnInkBrushChanged));
    private static readonly DependencyProperty SurfaceBrushProperty = DependencyProperty.Register(nameof(SurfaceBrush), typeof(Brush), typeof(AudioLevelBar),
        new FrameworkPropertyMetadata(null, FrameworkPropertyMetadataOptions.AffectsRender, OnSurfaceBrushChanged));

    public static readonly DependencyProperty PeakProperty = DependencyProperty.Register(nameof(Peak), typeof(double), typeof(AudioLevelBar),
        new FrameworkPropertyMetadata(0d, FrameworkPropertyMetadataOptions.AffectsRender));

    private Brush? _trackBrush;
    private Brush? _inkBrush;
    private Pen? _tickPen;

    public AudioLevelBar()
    {
        SetResourceReference(TrackBrushProperty, "Line");
        SetResourceReference(InkBrushProperty, "Accent");
        SetResourceReference(SurfaceBrushProperty, "Surface");
    }

    private Brush? TrackBrush => (Brush?)GetValue(TrackBrushProperty);
    private Brush? InkBrush => (Brush?)GetValue(InkBrushProperty);
    private Brush? SurfaceBrush => (Brush?)GetValue(SurfaceBrushProperty);

    public double Peak { get => (double)GetValue(PeakProperty); set => SetValue(PeakProperty, value); }
    public double FilledFraction => AudioLevelEnvelope.Fill(Peak);

    private static void OnTrackBrushChanged(DependencyObject sender, DependencyPropertyChangedEventArgs args) =>
        ((AudioLevelBar)sender)._trackBrush = args.NewValue as Brush;

    private static void OnInkBrushChanged(DependencyObject sender, DependencyPropertyChangedEventArgs args) =>
        ((AudioLevelBar)sender)._inkBrush = args.NewValue as Brush;

    private static void OnSurfaceBrushChanged(DependencyObject sender, DependencyPropertyChangedEventArgs args)
    {
        var bar = (AudioLevelBar)sender;
        if (args.NewValue is Brush brush)
        {
            Brush penBrush = brush.IsFrozen ? brush : brush.CloneCurrentValue();
            if (penBrush.CanFreeze) penBrush.Freeze();
            var pen = new Pen(penBrush, 1);
            if (pen.CanFreeze) pen.Freeze();
            bar._tickPen = pen;
        }
        else
        {
            bar._tickPen = null;
        }
    }

    protected override void OnRender(DrawingContext drawingContext)
    {
        base.OnRender(drawingContext);
        if (ActualWidth <= 0 || ActualHeight <= 0) return;
        Brush? track = _trackBrush ?? TrackBrush;
        Brush? ink = _inkBrush ?? InkBrush;
        if (track is not null) drawingContext.DrawRectangle(track, null, new Rect(0, 0, ActualWidth, ActualHeight));
        if (ink is not null) drawingContext.DrawRectangle(ink, null, new Rect(0, 0, ActualWidth * FilledFraction, ActualHeight));
        if (_tickPen is Pen pen)
        {
            foreach (double tick in Ticks)
                drawingContext.DrawLine(pen, new Point(Math.Round(ActualWidth * tick), 0), new Point(Math.Round(ActualWidth * tick), ActualHeight));
        }
    }
}
