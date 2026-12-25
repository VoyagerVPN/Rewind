using System.Windows;
using System.Windows.Input;
using System.Windows.Media;

namespace Rewind.Preview;
public sealed record StorageSlice(string Name, long Bytes, Color Color);
public sealed class StorageDonut : FrameworkElement
{
    private static readonly Typeface UiTypeface = new("Segoe UI");
    private readonly Dictionary<Color, SolidColorBrush> _brushes = [];
    private IReadOnlyList<StorageSlice> _slices = [];
    private StreamGeometry?[] _cachedGeometries = [];
    private double _cachedWidth = -1, _cachedHeight = -1;
    private int _cachedSelected = -2;
    private long _total;
    private int _clips, _selected = -1;
    public event EventHandler<int>? Selected;
    public StorageDonut()
    {
        Cursor = Cursors.Hand;
        MouseMove += (_, args) => { int index = Hit(args.GetPosition(this)); ToolTip = index < 0 ? null : _slices[index].Name + " · " + OverlayWindow.FormatBytes(_slices[index].Bytes); };
        MouseLeftButtonDown += (_, args) => { int index = Hit(args.GetPosition(this)); if (index >= 0) { ActivateSlice(index); args.Handled = true; } };
    }
    public void SetSlices(IReadOnlyList<StorageSlice> slices, long total, int clips)
    {
        _slices = slices; _total = total; _clips = clips; _selected = -1;
        _cachedGeometries = []; _cachedWidth = -1; _cachedHeight = -1; _cachedSelected = -2;
        InvalidateVisual();
    }
    public void Select(int index) { if (_selected == index) return; _selected = index; InvalidateVisual(); }
    public void ActivateSlice(int index) { if (index < 0 || index >= _slices.Count) throw new ArgumentOutOfRangeException(nameof(index)); Select(index); Selected?.Invoke(this, index); }
    private SolidColorBrush BrushFor(Color color)
    {
        if (!_brushes.TryGetValue(color, out SolidColorBrush? brush))
        {
            brush = new SolidColorBrush(color);
            brush.Freeze();
            _brushes[color] = brush;
        }
        return brush;
    }
    private int Hit(Point point)
    {
        double x = point.X - ActualWidth / 2, y = point.Y - ActualHeight / 2;
        double radius = Math.Min(ActualWidth, ActualHeight) / 2 - 4, distance = Math.Sqrt(x * x + y * y);
        if (distance > radius || distance < radius - 26) return -1;
        double angle = (Math.Atan2(y, x) + Math.PI / 2 + Math.PI * 2) % (Math.PI * 2), sum = _slices.Sum(slice => (double)slice.Bytes), end = 0;
        for (int index = 0; index < _slices.Count; index++) { end += _slices[index].Bytes / Math.Max(1, sum) * Math.PI * 2; if (angle < end) return index; }
        return -1;
    }
    private void EnsureGeometries(Point center, double radius)
    {
        if (_cachedGeometries.Length == _slices.Count &&
            _cachedSelected == _selected &&
            Math.Abs(_cachedWidth - ActualWidth) < .01 &&
            Math.Abs(_cachedHeight - ActualHeight) < .01) return;
        _cachedWidth = ActualWidth;
        _cachedHeight = ActualHeight;
        _cachedSelected = _selected;
        _cachedGeometries = new StreamGeometry?[_slices.Count];
        double sum = _slices.Sum(slice => (double)slice.Bytes), angle = -Math.PI / 2;
        Point At(double r, double a) => new(center.X + r * Math.Cos(a), center.Y + r * Math.Sin(a));
        for (int index = 0; index < _slices.Count; index++)
        {
            double span = _slices[index].Bytes / Math.Max(1, sum) * Math.PI * 2;
            if (span <= 0) continue;
            double end = angle + Math.Min(span, Math.PI * 2 - .0001), inner = radius - (index == _selected ? 24 : 18);
            var geometry = new StreamGeometry();
            using (StreamGeometryContext path = geometry.Open())
            {
                path.BeginFigure(At(radius, angle), true, true);
                path.ArcTo(At(radius, end), new Size(radius, radius), 0, span > Math.PI, SweepDirection.Clockwise, true, false);
                path.LineTo(At(inner, end), true, false);
                path.ArcTo(At(inner, angle), new Size(inner, inner), 0, span > Math.PI, SweepDirection.Counterclockwise, true, false);
            }
            geometry.Freeze();
            _cachedGeometries[index] = geometry;
            angle += span;
        }
    }
    protected override void OnRender(DrawingContext drawingContext)
    {
        base.OnRender(drawingContext); var center = new Point(ActualWidth / 2, ActualHeight / 2);
        double radius = Math.Min(ActualWidth, ActualHeight) / 2 - 4;
        if (radius <= 0) return;
        EnsureGeometries(center, radius);
        for (int index = 0; index < _slices.Count; index++)
            if (_cachedGeometries[index] is StreamGeometry geometry)
                drawingContext.DrawGeometry(BrushFor(_slices[index].Color), null, geometry);
        double pixelsPerDip = VisualTreeHelper.GetDpi(this).PixelsPerDip;
        void Text(string text, int size, double y, Brush brush)
        { var formatted = new FormattedText(text, Localization.Culture, FlowDirection.LeftToRight, UiTypeface, size, brush, pixelsPerDip); drawingContext.DrawText(formatted, new Point(center.X - formatted.Width / 2, center.Y + y)); }
        StorageSlice? selected = _selected >= 0 && _selected < _slices.Count ? _slices[_selected] : null;
        Text(OverlayWindow.FormatBytes(selected?.Bytes ?? _total), 21, -22, Brushes.Gainsboro);
        Text(selected is not null && _total > 0 ? Localization.Format("Format.StoragePercent", 100d * selected.Bytes / _total) : Localization.Format("Format.ClipCount", _clips), 11, 12, Brushes.Gray);
    }
}
