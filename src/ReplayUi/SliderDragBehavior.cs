using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Media.Media3D;

namespace Rewind.Preview;

public static class SliderDragBehavior
{
    private static readonly MouseButtonEventHandler DownHandler = Down;

    public static readonly DependencyProperty EnabledProperty = DependencyProperty.RegisterAttached("Enabled", typeof(bool), typeof(SliderDragBehavior),
        new PropertyMetadata(false, (sender, args) =>
        {
            if (sender is not Slider slider) return;
            if ((bool)args.NewValue)
            {
                slider.AddHandler(UIElement.PreviewMouseLeftButtonDownEvent, DownHandler, true);
                slider.PreviewMouseMove += Move; slider.PreviewMouseLeftButtonUp += Up;
            }
            else
            {
                slider.RemoveHandler(UIElement.PreviewMouseLeftButtonDownEvent, DownHandler);
                slider.PreviewMouseMove -= Move; slider.PreviewMouseLeftButtonUp -= Up;
            }
        }));
    public static bool GetEnabled(DependencyObject source) => (bool)source.GetValue(EnabledProperty);
    public static void SetEnabled(DependencyObject source, bool value) => source.SetValue(EnabledProperty, value);
    private static void Down(object sender, MouseButtonEventArgs args)
    {
        var slider = (Slider)sender;
        if (!slider.IsEnabled) return;
        slider.Focus();
        // Клик по самому Thumb пропускаем к стандартному обработчику, чтобы срабатывали Thumb.IsDragging и DragStarted.
        if (!args.Handled && slider.Template.FindName("PART_Track", slider) is Track track && IsClickOnThumb(track, args))
            return;
        slider.CaptureMouse(); Update(slider, args); args.Handled = true;
    }
    private static void Move(object sender, MouseEventArgs args)
    {
        var slider = (Slider)sender;
        if (Mouse.Captured != slider || args.LeftButton != MouseButtonState.Pressed) return;
        Update(slider, args); args.Handled = true;
    }
    private static void Up(object sender, MouseButtonEventArgs args)
    {
        var slider = (Slider)sender;
        if (Mouse.Captured != slider) return;
        Update(slider, args); slider.ReleaseMouseCapture(); args.Handled = true;
    }
    private static void Update(Slider slider, MouseEventArgs args)
    {
        if (slider.Template.FindName("PART_Track", slider) is not Track track) return;
        SetPointerValue(slider, args.GetPosition(track));
    }

    private static bool IsClickOnThumb(Track track, MouseButtonEventArgs args)
    {
        if (track.Thumb is not Thumb thumb) return false;
        if (thumb.IsMouseOver) return true;
        if (args.OriginalSource is DependencyObject source && IsDescendantOf(source, thumb)) return true;
        Point point = args.GetPosition(thumb);
        return point.X >= 0 && point.X <= thumb.ActualWidth && point.Y >= 0 && point.Y <= thumb.ActualHeight;
    }

    private static bool IsDescendantOf(DependencyObject? current, DependencyObject ancestor)
    {
        while (current is not null)
        {
            if (ReferenceEquals(current, ancestor)) return true;
            current = current is Visual or Visual3D
                ? VisualTreeHelper.GetParent(current)
                : LogicalTreeHelper.GetParent(current);
        }
        return false;
    }

    public static void SetPointerValue(Slider slider, Point point, double grabOffset = 0)
    {
        if (slider.Template.FindName("PART_Track", slider) is not Track track) return;
        double thumb = track.Thumb.ActualWidth;
        double width = track.ActualWidth - thumb;
        if (width <= 0) return;
        // Абсолютная позиция не зависит от предыдущего Value и задержки layout.
        double fraction = Math.Clamp((point.X - grabOffset - thumb / 2) / width, 0, 1);
        if (slider.IsDirectionReversed) fraction = 1 - fraction;
        double value = slider.Minimum + fraction * (slider.Maximum - slider.Minimum);
        if (slider.IsSnapToTickEnabled)
        {
            if (slider.Ticks.Count > 0) value = slider.Ticks.Append(slider.Minimum).Append(slider.Maximum).MinBy(tick => Math.Abs(tick - value));
            else if (slider.TickFrequency > 0) value = slider.Minimum + Math.Round((value - slider.Minimum) / slider.TickFrequency, MidpointRounding.AwayFromZero) * slider.TickFrequency;
        }
        if (double.IsFinite(value)) slider.SetCurrentValue(RangeBase.ValueProperty, Math.Clamp(value, slider.Minimum, slider.Maximum));
    }
}
