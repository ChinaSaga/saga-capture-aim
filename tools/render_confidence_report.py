"""Render the completed calibration JSON into a Chinese report and static chart."""
import argparse
import json
from pathlib import Path


def percent(value):
    return f'{value*100:.2f}%'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('data', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    result = json.loads(args.data.read_text(encoding='utf-8'))
    if not result['status']['complete']:
        raise ValueError('Only a completed full run may be published')
    rows = result['rows']
    ref = rows[-1]['full_at_050']
    text = [
        '# 识别精度标定结果（2026-11-09）', '',
        f"已对验证集全部 **{result['status']['total']:,} 张图片、13 个 ONNX 档位**完成生产 DirectML 路径评测。",
        f"整图 640/0.50 基准：精确率 **{percent(ref['precision'])}**，召回率 **{percent(ref['recall'])}**，TP={ref['tp']:,}、FP={ref['fp']:,}、FN={ref['fn']:,}。", '',
        '以下汇总除准星外的八类；原始计数文件保留全部九类。匹配 IoU≥0.50、NMS=0.55、最多 99 框。这些是固定阈值指标，不是 mAP。', '',
        f"原生裁剪共使用 **{rows[-1]['crop_reference']['frames']:,} 张**原图不小于640的图片；其余图片只参加整图测试。", '',
        '## 各档固定值', '',
        '整图阈值回答“同一张图片缩放后如何接近 640 的总体召回率”；程序实际采用原生中心裁剪，因此内置的是右列。网页识别精度设为 50 时，实际使用右列数值。', '',
        '| 输入尺寸 | 整图接近基准召回的阈值 | 整图召回率 | 整图精确率 | 程序内置阈值（裁剪） |',
        '|---:|---:|---:|---:|---:|',
    ]
    for row in rows:
        m = row['full_equal_recall']
        text.append(f"| {row['size']} | {row['equal_recall_threshold']:.2f} | {percent(m['recall'])} | {percent(m['precision'])} | {row['runtime_threshold']:.2f} |")
    text += ['', '阈值由标定子集选择，表中指标是在全部图片上汇总的实际结果，因此“接近基准”不表示逐项完全相等。若最低 0.01 仍无法达到基准，表中仍显示它的实际召回率，不把它称为等效。', '',
             '## 切档后保留了多少基准正确目标', '',
             '每个档位只比较同一裁剪区域内完整可见的目标；不同档位的分母不同。保留率只统计 640/0.50 已正确检出的目标。', '',
             '| 档位 | 原0.50保留率 | 补偿后保留率 | 检查子集保留率 | 原0.50精确率 | 补偿后精确率 | 640同区域精确率 |',
             '|---:|---:|---:|---:|---:|---:|---:|---:|']
    for row in rows:
        text.append('| '+ ' | '.join([str(row['size']),
            percent(row['retained_at_050']['recall']),percent(row['retained_runtime']['recall']),
            percent(row['check_retained_runtime']['recall']),percent(row['crop_at_050']['precision']),
            percent(row['crop_runtime']['precision']),percent(row['crop_reference']['precision'])])+' |')
    text += ['', '## 误检与漏检的代价', '',
             '| 档位 | 标注目标数 | 原0.50 TP / FP / FN | 补偿后 TP / FP / FN | 新增正确检出 | 新增误检 |',
             '|---:|---:|---:|---:|---:|---:|']
    for row in rows:
        a,b=row['crop_at_050'],row['crop_runtime']
        text.append(f"| {row['size']} | {b['gt']:,} | {a['tp']:,} / {a['fp']:,} / {a['fn']:,} | {b['tp']:,} / {b['fp']:,} / {b['fn']:,} | {b['tp']-a['tp']:+,} | {b['fp']-a['fp']:+,} |")
    text += ['', '![标定对比](识别精度标定对比.png)', '',
             '## 采用方式与限制', '',
             '- 已选择“优先少丢框，允许明显增加误检”；按 99% 基准正确目标保留率目标选取最高可行阈值。不能达到时，保留距扫描最大值不超过 0.2 个百分点的结果，再施加小档阈值不高于大档的约束。',
             '- 阈值只由约80%的标定子集确定，约20%的检查子集仅复核。按文件名哈希拆分，不能当作独立录像或独立场景的外部验证。',
             '- 静态图片的保留率不等于连续视频永不丢框。裁剪外目标、严重遮挡、未产生候选框、定位误差或 NMS 抑制不能仅通过降阈值解决。',
             '- 更低阈值不保证更高精确率。小模型无法在所有图片上达到640的同等效果；报告同时列出召回收益和误检数量。',
             '- 程序的网页基准仍可修改，非0.50时按各档固定系数等比例相乘；其它NMS、其它权重、其它后端或实战分布应重新验证。',
             '- 本次实测为 ONNX/DirectML；NCNN/TRT 属于同源阈值迁移。当前内置比例按模型组档位直接应用，不再依赖伴随 ONNX 或文件指纹。',
             '', '使用、比例规则、完整方法和复现命令见 [识别精度自动补偿](识别精度自动补偿.md)。机器可读结果和模型 SHA-256 见 [标定数据](confidence-calibration.json)。', '']
    args.output.mkdir(parents=True, exist_ok=True)
    (args.output/'识别精度标定结果.md').write_text('\n'.join(text), encoding='utf-8')

    import matplotlib
    matplotlib.use('Agg')
    import matplotlib.pyplot as plt
    from matplotlib.ticker import PercentFormatter
    plt.rcParams['font.sans-serif']=['Microsoft YaHei','SimHei','DejaVu Sans']
    plt.rcParams['axes.unicode_minus']=False
    x=[r['size'] for r in rows]
    fig,axes=plt.subplots(3,1,figsize=(12,10),sharex=True,layout='constrained')
    axes[0].plot(x,[r['full_at_050']['recall'] for r in rows],'o-',label='整图：固定0.50')
    axes[0].plot(x,[r['full_equal_recall']['recall'] for r in rows],'o-',label='整图：调整阈值')
    axes[0].axhline(ref['recall'],color='#64748b',ls='--',label='640 / 0.50基准')
    axes[0].set_title('整图召回率：降低阈值能补回一部分目标')
    axes[1].plot(x,[r['retained_at_050']['recall'] for r in rows],'o-',label='裁剪：固定0.50')
    axes[1].plot(x,[r['retained_runtime']['recall'] for r in rows],'o-',label='裁剪：程序补偿值')
    axes[1].axhline(.99,color='#64748b',ls='--',label='99%选择目标')
    axes[1].set_title('同一区域中，640正确检出的目标在小档位上的保留率')
    axes[2].plot(x,[r['crop_at_050']['precision'] for r in rows],'o-',label='裁剪：固定0.50')
    axes[2].plot(x,[r['crop_runtime']['precision'] for r in rows],'o-',label='裁剪：程序补偿值')
    axes[2].plot(x,[r['crop_reference']['precision'] for r in rows],'--',label='640同区域基准')
    axes[2].set_title('减少漏检的代价：精确率降低，误检增加')
    for ax in axes:
        ax.yaxis.set_major_formatter(PercentFormatter(1))
        ax.grid(alpha=.2);ax.legend(loc='lower right',ncol=3,fontsize=9)
        ax.spines[['top','right']].set_visible(False)
    axes[-1].set_xticks(x);axes[-1].set_xlabel('模型输入尺寸')
    fig.suptitle('48,949张验证图片 · ONNX / DirectML · IoU50 · NMS 0.55\n原生裁剪仅使用原图≥640的子集，比较相同可评价目标',fontsize=14)
    fig.savefig(args.output/'识别精度标定对比.png',dpi=160)
    plt.close(fig)


if __name__=='__main__':
    main()
