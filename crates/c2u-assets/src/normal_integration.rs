//! Least-squares height reconstruction on a periodic pixel grid.

use std::f32::consts::TAU;
use std::ops::{Add, Mul, Sub};

#[derive(Clone, Copy, Default)]
struct Complex {
    re: f32,
    im: f32,
}

impl Add for Complex {
    type Output = Self;

    fn add(self, other: Self) -> Self {
        Self {
            re: self.re + other.re,
            im: self.im + other.im,
        }
    }
}

impl Sub for Complex {
    type Output = Self;

    fn sub(self, other: Self) -> Self {
        Self {
            re: self.re - other.re,
            im: self.im - other.im,
        }
    }
}

impl Mul for Complex {
    type Output = Self;

    fn mul(self, other: Self) -> Self {
        Self {
            re: self.re * other.re - self.im * other.im,
            im: self.re * other.im + self.im * other.re,
        }
    }
}

struct Fft {
    swaps: Vec<(usize, usize)>,
    roots: Vec<Complex>,
}

impl Fft {
    fn new(len: usize) -> Self {
        let shift = usize::BITS - len.trailing_zeros();
        let swaps = (1..len)
            .filter_map(|i| {
                let j = i.reverse_bits() >> shift;
                (i < j).then_some((i, j))
            })
            .collect();
        let roots = (0..len / 2)
            .map(|i| {
                let (im, re) = (-TAU * i as f32 / len as f32).sin_cos();
                Complex { re, im }
            })
            .collect();
        Self { swaps, roots }
    }

    fn transform(&self, values: &mut [Complex], inverse: bool) {
        for &(i, j) in &self.swaps {
            values.swap(i, j);
        }
        let mut step = values.len() / 2;
        let mut span = 2;
        let sign = if inverse { -1.0 } else { 1.0 };
        while step > 0 {
            let half = span / 2;
            for chunk in values.chunks_exact_mut(span) {
                let (left, right) = chunk.split_at_mut(half);
                for ((a, b), root) in left
                    .iter_mut()
                    .zip(right)
                    .zip(self.roots.iter().step_by(step))
                {
                    let rotated = *b
                        * Complex {
                            re: root.re,
                            im: root.im * sign,
                        };
                    *b = *a - rotated;
                    *a = *a + rotated;
                }
            }
            step /= 2;
            span *= 2;
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct Size {
    pub width: usize,
    pub height: usize,
}

impl Size {
    pub(crate) fn len(self) -> usize {
        self.width * self.height
    }
}

pub(crate) fn resample(pixels: &[f32], from: Size, to: Size) -> Vec<f32> {
    let axis = |old: usize, new: usize| {
        (0..new).map(move |i| {
            let center = (i as f64 + 0.5) * old as f64 / new as f64 - 0.5;
            let left = center.floor();
            let j = (left as isize).rem_euclid(old as isize) as usize;
            (j, (j + 1) % old, (center - left) as f32)
        })
    };
    let columns: Vec<_> = axis(from.width, to.width).collect();
    let mut result = Vec::with_capacity(to.len());
    for (y0, y1, wy) in axis(from.height, to.height) {
        let row0 = &pixels[y0 * from.width..];
        let row1 = &pixels[y1 * from.width..];
        for &(x0, x1, wx) in &columns {
            let top = row0[x0] + (row0[x1] - row0[x0]) * wx;
            let bottom = row1[x0] + (row1[x1] - row1[x0]) * wx;
            result.push(top + (bottom - top) * wy);
        }
    }
    result
}

/// Reconstruct the periodic surface whose gradients best fit the normal map.
/// The non-integrable component and the unconstrained mean height are discarded.
pub(crate) fn integrate(slope_x: &[f32], slope_y: &[f32], size: Size) -> Vec<f32> {
    let grid = Size {
        width: size.width.next_power_of_two(),
        height: size.height.next_power_of_two(),
    };
    let slopes =
        (size != grid).then(|| (resample(slope_x, size, grid), resample(slope_y, size, grid)));
    let (slope_x, slope_y) = slopes
        .as_ref()
        .map_or((slope_x, slope_y), |(x, y)| (&x[..], &y[..]));
    let Size { width, height } = grid;
    let scale_x = size.width as f32 / width as f32 * 0.5;
    let scale_y = size.height as f32 / height as f32 * 0.5;
    let mut spectrum = Vec::with_capacity(grid.len());
    for y in 0..height {
        let row = y * width;
        let up = (y + height - 1) % height * width;
        let down = (y + 1) % height * width;
        for x in 0..width {
            let left = (x + width - 1) % width;
            let right = (x + 1) % width;
            // Difference of adjacent edge gradients after averaging to staggered edges.
            let re = (slope_x[row + right] - slope_x[row + left]) * scale_x
                + (slope_y[down + x] - slope_y[up + x]) * scale_y;
            spectrum.push(Complex { re, im: 0.0 });
        }
    }

    let horizontal = Fft::new(width);
    let vertical = Fft::new(height);
    for row in spectrum.chunks_exact_mut(width) {
        horizontal.transform(row, false);
    }
    let mut column = vec![Complex::default(); height];
    let eigenvalues = |len: usize| {
        (0..len).map(move |i| {
            let frequency = i.min(len - i);
            -4.0 * (TAU * 0.5 * frequency as f32 / len as f32).sin().powi(2)
        })
    };
    let ly: Vec<_> = eigenvalues(height).collect();
    let normalization = (grid.len() as f32).recip();
    for (x, lx) in eigenvalues(width).enumerate() {
        for (value, row) in column.iter_mut().zip(spectrum.chunks_exact(width)) {
            *value = row[x];
        }
        vertical.transform(&mut column, false);
        // Periodic Poisson equation, diagonal in Fourier space. DC is free and set to zero.
        if x == 0 {
            column[0] = Complex::default();
        }
        for (value, &ly) in column.iter_mut().zip(&ly).skip(usize::from(x == 0)) {
            let multiplier = normalization / (lx + ly);
            value.re *= multiplier;
            value.im *= multiplier;
        }
        vertical.transform(&mut column, true);
        for (value, row) in column.iter().zip(spectrum.chunks_exact_mut(width)) {
            row[x] = *value;
        }
    }
    for row in spectrum.chunks_exact_mut(width) {
        horizontal.transform(row, true);
    }
    let height: Vec<_> = spectrum.into_iter().map(|point| point.re).collect();
    if grid == size {
        height
    } else {
        resample(&height, grid, size)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reconstructs_periodic_surface_across_both_axes() {
        for size in [
            Size {
                width: 32,
                height: 16,
            },
            Size {
                width: 31,
                height: 19,
            },
        ] {
            let (mut x_slopes, mut y_slopes, mut expected) = (Vec::new(), Vec::new(), Vec::new());
            for y in 0..size.height {
                for x in 0..size.width {
                    let wx = TAU / size.width as f32;
                    let wy = 2.0 * TAU / size.height as f32;
                    let x = wx * x as f32;
                    let y = wy * y as f32;
                    x_slopes.push(wx * x.cos() + 0.3);
                    y_slopes.push(-0.5 * wy * y.sin() - 0.2);
                    expected.push(x.sin() + 0.5 * y.cos());
                }
            }
            let fitted = integrate(&x_slopes, &y_slopes, size);
            for (actual, expected) in fitted.into_iter().zip(expected) {
                assert!((actual - expected).abs() < 0.07, "{actual} != {expected}");
            }
        }
    }

    #[test]
    fn supports_one_pixel_axis_and_rejects_constant_slope() {
        let size = Size {
            width: 1,
            height: 8,
        };
        assert!(
            integrate(&[0.4; 8], &[0.3; 8], size)
                .iter()
                .all(|&h| h == 0.0)
        );
    }
}
