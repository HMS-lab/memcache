# MemCache connects to the Grafana+Prometheus tutorial

The version currently in use is gravana-10.4.2 and prometheus-3.12.0. A small version of the download needs to be selected according to the structure of the server.

下载地址：

- **Grafana**：<https://grafana.com/grafana/download/10.4.2?platform=arm>
- **Prometheus**：<https://prometheus.io/download/>

First, the server structure needs to be confirmed and can be viewed by the following command:

```bash
uname -a
```

## 1. 下载和解压文件

**Grafana**

According to the server structure, download the corresponding Grafana version:

```bash
wget https://dl.grafana.com/enterprise/release/grafana-enterprise-10.4.2.linux-arm64.tar.gz --no-check-certificate
tar -zxvf grafana-enterprise-10.4.2.linux-arm64.tar.gz
```

**Prometheus**

Similarly, according to the server structure, download the corresponding Prometheus version:

```bash
wget https://github.com/prometheus/prometheus/releases/download/v3.12.0/prometheus-3.12.0.linux-arm64.tar.gz
tar -zxvf prometheus-3.12.0.linux-arm64.tar.gz
```

## 2. 启动服务

**Prometheus**

Modify prometheus.yml files to add intercept ports and targets:

```yaml
# my global config
global:
  scrape_interval: 15s # Set the scrape interval to every 15 seconds. Default is every 1 minute.
  evaluation_interval: 15s # Evaluate rules every 15 seconds. The default is every 1 minute.
  # scrape_timeout is set to the global default (10s).

# Alertmanager configuration
alerting:
  alertmanagers:
    - static_configs:
        - targets:
          # - alertmanager:9093

# Load rules once and periodically evaluate them according to the global 'evaluation_interval'.
rule_files:
  # - "first_rules.yml"
  # - "second_rules.yml"

# A scrape configuration containing exactly one endpoint to scrape:
# Here it's Prometheus itself.
scrape_configs:
  # The job name is added as a label `job=<job_name>` to any timeseries scraped from this config.
  - job_name: "prometheus"

    # metrics_path defaults to '/metrics'
    # scheme defaults to 'http'.

    static_configs:
      - targets: ["141.61.39.235:8000"]
       # The label name is added as a label `label_name=<label_value>` to any timeseries scraped from this config.
        labels:
          app: "prometheus"
```

启动Prometheus：

```bash
cd prometheus-3.12.0.linux-arm64
./prometheus --config.file=prometheus.yml
```

启动Grafana：

```bash
cd grafana-v10.4.2/
./bin/grafana server
```

## 3. 配置Grafana

1. Opens the browser to access the Web interface in Grafana: <http://141.61.39.235:3000/>.

2. Use the default username and password admin login and set the new password.

3. Add Prometheus data source:

    Selects on the left menus - > Data Sources - > Add data source.

4. Select Prometheus.

    Enter the URL of Prometheus, for example <http://141.61.39.235:9090/>, in the HTTP section.

5. Click Save & Test.

## 4. 创建仪表盘

1. In Grafana, choose Dashboard-- > new.

2. Adds a new panel, selects Add Query, selects the Prometheus data source that you have just added.

3. Select the indicator you want to display, such as the related indicator for MemCache.

You can also select the existing template for the Import after Dashboard - > new:

- Template 1

    ```text
    https://gitcode.com/Ascend/memcache/blob/master/example/metrics/memcache_dashboard_graph.json
    ```

    效果展示图

    ![1FF81AF5-30BB-4E19-8BAA-7EE50CE9DBE7.jpg](https://raw.gitcode.com/user-images/assets/7672915/d6e337f2-54ca-4e83-87d4-07b4b377ba8f/1FF81AF5-30BB-4E19-8BAA-7EE50CE9DBE7.jpg '1FF81AF5-30BB-4E19-8BAA-7EE50CE9DBE7.jpg')

- Template 2

    ```text
    https://gitcode.com/Ascend/memcache/blob/master/example/metrics/memcache_dashboard_math.json
    ```

    效果展示图

    ![A3A78D98-4979-45FE-F22A-CF03D292611F.jpg](https://raw.gitcode.com/user-images/assets/7672915/5df55eb2-bec4-45a0-a71d-cb34a708f9c7/A3A78D98-4979-45FE-F22A-CF03D292611F.jpg 'A3A78D98-4979-45FE-F22A-CF03D292611F.jpg')
