
#include <zephyr/bluetooth/conn.h> // connection callbacks
#include <zephyr/bluetooth/hci.h>  // BT_HCI_ERR_* reason codes
#include <string.h>                // memcpy


#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/sensor.h> // something tells me its need to read the onboard temp sensor
#include <zephyr/sys/printk.h>     // for printing on console

#include <zephyr/bluetooth/bluetooth.h> //  for using bluetooth stack. switching BLE to ON  and advertising.
//
#include <zephyr/bluetooth/gatt.h> // GATT table and everything that happens once a phone is connected.

#include <zephyr/bluetooth/uuid.h> // holds the IDs, meaning the names of services and characteristics.
#include <zephyr/sys/byteorder.h>  // byte order manipulation

#include <zephyr/pm/device.h> // To get the UART device(to turn it off when we're Toggling  to low power mode)
// code to get the actual UART DEVICE
static const struct device *const console = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
static volatile bool low_power;

static int16_t current_temp; // Units of 0.01 C per BLE spec (0x2A6E)
static bool notify_enabled;

/* Called when the phone/client toggles Notifications on or off */
static void temp_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
    notify_enabled = (value == BT_GATT_CCC_NOTIFY);
}

/* Called if the phone/client manually hits "Read" */
static ssize_t read_temp(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                         void *buf, uint16_t len, uint16_t offset)
{
    return bt_gatt_attr_read(conn, attr, buf, len, offset,
                             &current_temp, sizeof(current_temp));
}

BT_GATT_SERVICE_DEFINE(ess_svc,

                       // Service is like a folder, it holds a group of characterstics or files to be sent via BLE
                       BT_GATT_PRIMARY_SERVICE(BT_UUID_ESS),

                       // This is like a file in a folder, i.e. temp is a file inside the folder(service)
                       BT_GATT_CHARACTERISTIC(BT_UUID_TEMPERATURE,
                                              BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                                              BT_GATT_PERM_READ,
                                              read_temp, NULL, &current_temp),

                       // Client Characterstic Configuration - like on ON\OFF switch
                       BT_GATT_CCC(temp_ccc_cfg_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

                       // This is called Characterstic User Description(CUD)
                       // A very simple description of the Characterstic
                       BT_GATT_CUD("nRF52840-DK die temperature - Varun's remote sensing demo", BT_GATT_PERM_READ), );

/* Service Data: ESS UUID (0x181A, little-endian) + temperature (int16, 0.01 C, little-endian) */
static uint8_t svc_data[8] = { BT_UUID_16_ENCODE(BT_UUID_ESS_VAL), 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };

/* Advertising packet: Flags + 16-bit ESS UUID */
static const struct bt_data ad[] = {
    BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
    BT_DATA_BYTES(BT_DATA_UUID16_ALL, BT_UUID_16_ENCODE(BT_UUID_ESS_VAL)),

    BT_DATA(BT_DATA_SVC_DATA16, svc_data, sizeof(svc_data)),   // now we're sending the temperature as well via the broadcast packet

    BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),

};


#define ADV_NORMAL BT_LE_ADV_CONN_FAST_1                                   // connectable, fast
#define ADV_BEACON BT_LE_ADV_PARAM(BT_LE_ADV_OPT_NONE, 3200, 3200, NULL)   // beacon, every 2 s
static struct bt_conn *current_conn;                                         // who's connected

/* Scan response packet: Device Name */
//static const struct bt_data sd[] = {
//    BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
//};



// (Re)start advertising with the parameters for the current mode.
// Runs on the system work queue: at boot, after a disconnect, and on a mode switch.
static void advertise(struct k_work *work)
{
    bt_le_adv_stop();   // harmless if not advertising
    int err = bt_le_adv_start(low_power ? ADV_BEACON : ADV_NORMAL,
                              ad, ARRAY_SIZE(ad), NULL, 0);
    if (err && !low_power) {
        printk("Advertising failed to start (err %d)\n", err);
    }
}
static K_WORK_DEFINE(advertise_work, advertise);

static void connected(struct bt_conn *conn, uint8_t err)
{
    if (err) {
        return;
    }
    current_conn = bt_conn_ref(conn);   // keep a handle so LE mode can disconnect it
    if (!low_power) {
        printk("Connected\n");
    }
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
    if (current_conn) {
        bt_conn_unref(current_conn);
        current_conn = NULL;
    }
    if (!low_power) {
        printk("Disconnected (reason 0x%02x)\n", reason);
    }
}

// The connection object is free again -> advertise again (in whichever mode we're in)
static void recycled(void)
{
    k_work_submit(&advertise_work);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
    .connected    = connected,
    .disconnected = disconnected,
    .recycled     = recycled,
};


// Struct for onboard temp sensor on the NRF dk board
const struct device *Temp_Sensor_Device_ptr = DEVICE_DT_GET_ANY(nordic_nrf_temp);

// struct for controlling the 4 onboaard LEDs on the board
static const struct gpio_dt_spec led0 = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);
static const struct gpio_dt_spec led1 = GPIO_DT_SPEC_GET(DT_ALIAS(led1), gpios);
static const struct gpio_dt_spec led2 = GPIO_DT_SPEC_GET(DT_ALIAS(led3), gpios);
static const struct gpio_dt_spec led3 = GPIO_DT_SPEC_GET(DT_ALIAS(led2), gpios);

// struct for reading pushbutton on the NRF board
//  button to change the direction of LED circling
static const struct gpio_dt_spec button = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);
// button to change the speed  of LED circling
static const struct gpio_dt_spec button1 = GPIO_DT_SPEC_GET(DT_ALIAS(sw1), gpios);
// button to change the speed  of LED circling
static const struct gpio_dt_spec button2 = GPIO_DT_SPEC_GET(DT_ALIAS(sw2), gpios);
// button to change the speed  of LED circling
static const struct gpio_dt_spec button3 = GPIO_DT_SPEC_GET(DT_ALIAS(sw3), gpios);

static struct gpio_callback button_cb;  // Zephyr keeps a list of these per GPIO port
static struct gpio_callback button1_cb; // Zephyr keeps a list of these per GPIO port
static struct gpio_callback button2_cb; // Zephyr keeps a list of these per GPIO port
static struct gpio_callback button3_cb; // Zephyr keeps a list of these per GPIO port

static volatile bool clockwise = true; // shared between the interrupt and main()

static volatile uint32_t speed = 400;

// Runs every 'speed' ms, in INTERRUPT context (timer expiry): short and quick
static void led_step(struct k_timer *timer)
{
    static uint8_t state = 0b00000001; // 'static' = keeps its value between calls

    gpio_pin_set_dt(&led0, state & (1 << 0));
    gpio_pin_set_dt(&led1, state & (1 << 1));
    gpio_pin_set_dt(&led2, state & (1 << 2));
    gpio_pin_set_dt(&led3, state & (1 << 3));

    if (clockwise)
    {
        state = (state < 0b00001000) ? (state << 1) : 0b00000001;
    }
    else
    {
        state = (state > 0b00000001) ? (state >> 1) : 0b00001000;
    }
}

K_TIMER_DEFINE(led_timer, led_step, NULL); // the timer, linked to that function

// Runs in a THREAD (the system work queue), 30 ms after the last edge.
// By then the contacts have settled, so the pin tells the truth.
static void debounce_done(struct k_work *work)
{
    if (gpio_pin_get_dt(&button) == 1)
    { // still held down -> a real press
        clockwise = !clockwise;
        printk("Direction: %s\n", clockwise ? "clockwise" : "anticlockwise");
    }
    // still released -> it was release bounce (or noise): ignore it
}

static K_WORK_DELAYABLE_DEFINE(debounce_work, debounce_done);

// Runs in INTERRUPT context the moment the button is pressed: keep it short
static void button_pressed(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
    k_work_reschedule(&debounce_work, K_MSEC(30)); // (re)start the 30 ms countdown
}

// Runs in a THREAD (the system work queue), 30 ms after the last edge.
// By then the contacts have settled, so the pin tells the truth.
static void debounce1_done(struct k_work *work)
{
    if (gpio_pin_get_dt(&button1) == 1)
    { // still held down -> a real press

        speed = (speed > 25) ? speed / 2 : 25;
        k_timer_start(&led_timer, K_MSEC(speed), K_MSEC(speed)); // new speed takes effect NOW

        printk("speed increased to : %u\n", speed);
    }
    // still released -> it was release bounce (or noise): ignore it
}
static K_WORK_DELAYABLE_DEFINE(debounce1_work, debounce1_done);

static void button1_pressed(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
    k_work_reschedule(&debounce1_work, K_MSEC(30));
}

// Runs in a THREAD (the system work queue), 30 ms after the last edge.
// By then the contacts have settled, so the pin tells the truth.
static void debounce2_done(struct k_work *work)
{
    if (gpio_pin_get_dt(&button2) == 1)
    { // still held down -> a real press

        speed = (speed < 400) ? speed * 2 : 400;
        k_timer_start(&led_timer, K_MSEC(speed), K_MSEC(speed)); // new speed takes effect NOW//
        printk("speed decreased to : %u\n", speed);
    }
    // still released -> it was release bounce (or noise): ignore it
}
static K_WORK_DELAYABLE_DEFINE(debounce2_work, debounce2_done);

static void button2_pressed(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
    k_work_reschedule(&debounce2_work, K_MSEC(30));
}

// Turn the direction/speed buttons on or off (Button 4 stays on, always)
static void set_control_buttons(bool enabled)
{
    gpio_flags_t mode = enabled ? GPIO_INT_EDGE_TO_ACTIVE : GPIO_INT_DISABLE;

    gpio_pin_interrupt_configure_dt(&button, mode);
    gpio_pin_interrupt_configure_dt(&button1, mode);
    gpio_pin_interrupt_configure_dt(&button2, mode);
}

// Runs in a THREAD (the system work queue), 30 ms after the last edge.
// By then the contacts have settled, so the pin tells the truth.
static void debounce3_done(struct k_work *work)
{
    if (gpio_pin_get_dt(&button3) == 1)
    { // still held down -> a real press
        low_power = !low_power;

        //so we're not just toggling the low_power flag, we're to disable all the other GPIOs for
        // the low_power mode to be respected. 
        if (low_power)
        {
            printk("Entering low-power mode\n");
            set_control_buttons(false);              // buttons 1-3 ignored from now on
            k_work_cancel_delayable(&debounce_work); // drop any press already in the pipeline
            k_work_cancel_delayable(&debounce1_work);
            k_work_cancel_delayable(&debounce2_work);
            k_timer_stop(&led_timer); // the LED "interrupt" is the timer
            gpio_pin_set_dt(&led0, 0);
gpio_pin_set_dt(&led1, 0);
gpio_pin_set_dt(&led2, 0);
gpio_pin_set_dt(&led3, 0);
            pm_device_action_run(console, PM_DEVICE_ACTION_SUSPEND);

        if (current_conn) {
            bt_conn_disconnect(current_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);  // drop the laptop
        } else {
            k_work_submit(&advertise_work);                                       // beacon now
        }

        }
        else
        {
            pm_device_action_run(console, PM_DEVICE_ACTION_RESUME);
            k_timer_start(&led_timer, K_MSEC(speed), K_MSEC(speed));
            set_control_buttons(true); // buttons 1-3 back

            k_work_submit(&advertise_work);   // back to connectable

            printk("Back to USB mode\n");
        }
    }
    // still released -> it was release bounce (or noise): igno re it
}
static K_WORK_DELAYABLE_DEFINE(debounce3_work, debounce3_done);

static void button3_pressed(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
    k_work_reschedule(&debounce3_work, K_MSEC(30));
}

int main(void)
{

    // a simple if statement which ORs 4 LED pin statuses,
    // so if either of the LED is not ready to work, program exits with -1
    if (!gpio_is_ready_dt(&led0) || !gpio_is_ready_dt(&led1) ||
        !gpio_is_ready_dt(&led2) || !gpio_is_ready_dt(&led3))
    {
        return -1;
    }

    // conditon to check if pushbutton(s) is not ready
    if (!gpio_is_ready_dt(&button) || !gpio_is_ready_dt(&button1) ||
        !gpio_is_ready_dt(&button2) || !gpio_is_ready_dt(&button3))
    {
        return -1;
    }

    // 1. make it an input (devicetree adds the pull-up and active-low)
    gpio_pin_configure_dt(&button, GPIO_INPUT);
    // 2. fire an interrupt when it goes from released to pressed
    gpio_pin_interrupt_configure_dt(&button, GPIO_INT_EDGE_TO_ACTIVE);
    // 3. tell Zephyr which function to call, for which pin
    gpio_init_callback(&button_cb, button_pressed, BIT(button.pin));
    gpio_add_callback(button.port, &button_cb);

    // 1. make it an input (devicetree adds the pull-up and active-low)
    gpio_pin_configure_dt(&button1, GPIO_INPUT);
    // 2. fire an interrupt when it goes from released to pressed
    gpio_pin_interrupt_configure_dt(&button1, GPIO_INT_EDGE_TO_ACTIVE);
    // 3. tell Zephyr which function to call, for which pin
    gpio_init_callback(&button1_cb, button1_pressed, BIT(button1.pin));
    gpio_add_callback(button1.port, &button1_cb);

    // 1. make it an input (devicetree adds the pull-up and active-low)
    gpio_pin_configure_dt(&button2, GPIO_INPUT);
    // 2. fire an interrupt when it goes from released to pressed
    gpio_pin_interrupt_configure_dt(&button2, GPIO_INT_EDGE_TO_ACTIVE);
    // 3. tell Zephyr which function to call, for which pin
    gpio_init_callback(&button2_cb, button2_pressed, BIT(button2.pin));
    gpio_add_callback(button2.port, &button2_cb);

    // 1. make it an input (devicetree adds the pull-up and active-low)
    gpio_pin_configure_dt(&button3, GPIO_INPUT);
    // 2. fire an interrupt when it goes from released to pressed
    gpio_pin_interrupt_configure_dt(&button3, GPIO_INT_EDGE_TO_ACTIVE);
    // 3. tell Zephyr which function to call, for which pin
    gpio_init_callback(&button3_cb, button3_pressed, BIT(button3.pin));
    gpio_add_callback(button3.port, &button3_cb);

    // condition to check if the temp sensor is ready and servicable
    if (!Temp_Sensor_Device_ptr || !device_is_ready(Temp_Sensor_Device_ptr))
    {
        printk("Temp sensor not ready\n");
        return -1;
    }

    // condition tocheck if BLuetooth is ready
    if (bt_enable(NULL) != 0)
    {
        printk("Bluetooth init failed\n");
        return -1;
    }

    // bluetooth was ready but advertisment across 3 channels failed due to some reason
  //  if (bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd)) != 0)
  //  {
  //      printk("Advertising failed to start\n");
  //      return -1;
  //  }

    k_work_submit(&advertise_work);   // start advertising (normal mode)

    // all OK, advertisment is progress
    printk("Advertising as %s\n", CONFIG_BT_DEVICE_NAME);

    struct sensor_value temp;

    // configureing the LEDs in Output mode starting OFF state
    gpio_pin_configure_dt(&led0, GPIO_OUTPUT_INACTIVE);
    gpio_pin_configure_dt(&led1, GPIO_OUTPUT_INACTIVE);
    gpio_pin_configure_dt(&led2, GPIO_OUTPUT_INACTIVE);
    gpio_pin_configure_dt(&led3, GPIO_OUTPUT_INACTIVE);

    // our word that rotates a 1 between the 4 LSBs of the word
    // uint8_t state = 0b00000001;

    k_timer_start(&led_timer, K_MSEC(speed), K_MSEC(speed)); // first tick, then every tick

    while (1)
    {
        if (sensor_sample_fetch(Temp_Sensor_Device_ptr) == 0 &&
            sensor_channel_get(Temp_Sensor_Device_ptr, SENSOR_CHAN_DIE_TEMP, &temp) == 0)
        {
            // val1 = integer part, val2 = millionths (divide by 10000 for 2 decimal places)
           if (!low_power){ printk("Die Temp: %d.%02d C\n", temp.val1, temp.val2 / 10000);}

            current_temp = sys_cpu_to_le16((int16_t)(temp.val1 * 100 + temp.val2 / 10000));
    memcpy(&svc_data[2], &current_temp, sizeof(current_temp));    // copy into the box
    
    uint32_t uptime_s = sys_cpu_to_le32(k_uptime_get_32() / 1000);   // seconds since boot
memcpy(&svc_data[4], &uptime_s, sizeof(uptime_s));

    
    bt_le_adv_update_data(ad, ARRAY_SIZE(ad), NULL, 0);           // send the fresh box
     


            if (notify_enabled)
            {
                bt_gatt_notify(NULL, &ess_svc.attrs[1], &current_temp, sizeof(current_temp));
            }
        }
        else
        {
            if (!low_power) { printk("Failed to read temp\n");}
        }

        //       // we're extracting state for each of the 4 LEDs individually by left shifting 1 and ANDinf with a 0x1(we only need the LSB)
        //       gpio_pin_set_dt(&led0, state & (1 << 0));
        //       gpio_pin_set_dt(&led1, state & (1 << 1));
        //       gpio_pin_set_dt(&led2, state & (1 << 2));
        //       gpio_pin_set_dt(&led3, state & (1 << 3));
        //
        //       // left shift by 1 bit
        //       // and if the result is greater than 0b00010000 then change the result to 0b00000001
        //       // this is done to turn one one LED at a time for the NRF's 4 rotating LEDs
        //
        //       if (clockwise)
        //       {
        //           state = (state < 0b00001000) ? (state << 1) : 0b00000001; // 1,2,4,8,1,...
        //       }
        //       else
        //       {
        //           state = (state > 0b00000001) ? (state >> 1) : 0b00001000; // 8,4,2,1,8,...
        //       }

        // k_msleep(1000);
        k_msleep(low_power ? 2000 : 1000);   
    }

    return 0;
}
